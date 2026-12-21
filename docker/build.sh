#!/usr/bin/env bash
# 构建 c-ffmpeg 镜像。
#
# 两个镜像共用同一套依赖收集逻辑，差别只在可执行文件与 Dockerfile：
#   push    一次性推流容器：PushStream        → docker/push/Dockerfile    （默认 c-ffmpeg:latest）
#   server  REST 推流服务容器：PushStreamServer → docker/server/Dockerfile （默认 c-ffmpeg-server:latest）
#
# 流程：
#   1. 用 ldd 收集宿主机上目标可执行文件的动态库依赖；
#   2. 排除 glibc 核心库（由基础镜像提供）与 CUDA/NPP（运行时挂载）；
#   3. 把可执行文件 + 依赖 so 拷到一个临时构建上下文，再 docker build。
#
# 用法：./docker/build.sh [push|server] [-t 镜像名]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "${HERE}/.." && pwd)"
BIN_SRC="${PROJECT}/build/avlaoflch"

TARGET="push"
if [ "$#" -gt 0 ] && [ "${1#-}" = "$1" ]; then
    TARGET="$1"
    shift
fi

case "${TARGET}" in
    push)   EXE="PushStream";       IMAGE="c-ffmpeg:latest" ;;
    server) EXE="PushStreamServer"; IMAGE="c-ffmpeg-server:latest" ;;
    *) echo "未知目标：${TARGET}（可选 push | server）" >&2; exit 1 ;;
esac

while getopts "t:" opt; do
    case "${opt}" in
        t) IMAGE="${OPTARG}" ;;
        *) echo "usage: $0 [push|server] [-t image]" >&2; exit 1 ;;
    esac
done

if [ ! -x "${BIN_SRC}/${EXE}" ]; then
    echo "未找到 ${BIN_SRC}/${EXE}，请先编译：" >&2
    echo "  cmake -S ${PROJECT} -B ${PROJECT}/build && cmake --build ${PROJECT}/build -j" >&2
    exit 1
fi

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/c-ffmpeg-image.XXXXXX")"
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/bin" "${STAGE}/lib" "${STAGE}/share"
install -m 0755 "${BIN_SRC}/${EXE}" "${STAGE}/bin/${EXE}"
install -m 0644 "${BIN_SRC}/libavlaoflch.so" "${STAGE}/bin/libavlaoflch.so"

# 服务默认 Logo：打进镜像，避免运行期依赖宿主机绝对路径
if [ "${TARGET}" = "server" ]; then
    LOGO_SRC="/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png"
    if [ -f "${LOGO_SRC}" ]; then
        install -m 0644 "${LOGO_SRC}" "${STAGE}/share/laoflch-mc-log.png"
    else
        echo ">> 未找到默认 Logo ${LOGO_SRC}，镜像将不带默认 Logo" >&2
    fi
fi

# 依赖闭包：需要与运行期一致的库搜索路径才能让 ldd 解析到自定义 FFmpeg
LD_LIBRARY_PATH="${BIN_SRC}:/workspace/ffmpeg/lib:/usr/local/lib:/usr/local/cuda/lib64:${HERE}/libcache:${LD_LIBRARY_PATH:-}" \
    ldd "${BIN_SRC}/${EXE}" \
    | awk '/=> \//{print $3} /^[[:space:]]*\/.*\.so/{print $1}' \
    | sort -u > "${STAGE}/deps.txt"

# glibc 核心库由基础镜像提供，拷进来反而会和镜像里的 ld.so 版本错配；
# CUDA/NPP（/usr/local/cuda-11.8）按约定改为运行时挂载。
grep -vE '^/usr/local/cuda/' "${STAGE}/deps.txt" \
    | grep -vE '/(libc|libm|libpthread|libdl|librt|libresolv|libutil|libanl|libthread_db|libBrokenLocale)\.so' \
    | grep -vE '/libnss_[^/]*\.so|ld-linux' > "${STAGE}/deps.copy" || true

copied=0
while IFS= read -r so; do
    [ -e "${so}" ] || continue
    # 解引用软链接，按 soname 命名拷入，避免镜像里再带一层链接
    install -m 0644 "$(readlink -f "${so}")" "${STAGE}/lib/$(basename "${so}")"
    copied=$((copied + 1))
done < "${STAGE}/deps.copy"

echo ">> 已收集 ${copied} 个依赖 so，开始构建镜像 ${IMAGE}（目标 ${TARGET} / ${EXE}）"
cp "${HERE}/${TARGET}/Dockerfile" "${HERE}/${TARGET}/entrypoint.sh" "${STAGE}/"
docker build -t "${IMAGE}" -f "${STAGE}/Dockerfile" "${STAGE}"
