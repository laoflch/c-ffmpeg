#!/usr/bin/env bash
# 构建 c-ffmpeg 推流镜像。
#
# 流程：
#   1. 用 ldd 收集宿主机上 PushStream 的动态库依赖；
#   2. 排除 glibc 核心库（由基础镜像提供）与 CUDA/NPP（运行时挂载）；
#   3. 把可执行文件 + 依赖 so 拷到一个临时构建上下文，再 docker build。
#
# 用法：./docker/build.sh [-t 镜像名]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "${HERE}/.." && pwd)"
BIN_SRC="${PROJECT}/build/avlaoflch"
IMAGE="${IMAGE:-c-ffmpeg:latest}"

while getopts "t:" opt; do
    case "${opt}" in
        t) IMAGE="${OPTARG}" ;;
        *) echo "usage: $0 [-t image]" >&2; exit 1 ;;
    esac
done

if [ ! -x "${BIN_SRC}/PushStream" ]; then
    echo "未找到 ${BIN_SRC}/PushStream，请先编译：" >&2
    echo "  cmake -S ${PROJECT} -B ${PROJECT}/build && cmake --build ${PROJECT}/build -j" >&2
    exit 1
fi

STAGE="$(mktemp -d /tmp/c-ffmpeg-image.XXXXXX)"
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/bin" "${STAGE}/lib"
install -m 0755 "${BIN_SRC}/PushStream" "${STAGE}/bin/PushStream"
install -m 0644 "${BIN_SRC}/libavlaoflch.so" "${STAGE}/bin/libavlaoflch.so"

# 依赖闭包：需要与运行期一致的库搜索路径才能让 ldd 解析到自定义 FFmpeg
LD_LIBRARY_PATH="${BIN_SRC}:/workspace/ffmpeg/lib:/usr/local/lib:/usr/local/cuda-11.8/lib64:${LD_LIBRARY_PATH:-}" \
    ldd "${BIN_SRC}/PushStream" \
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

echo ">> 已收集 ${copied} 个依赖 so，开始构建镜像 ${IMAGE}"
cp "${HERE}/Dockerfile" "${HERE}/entrypoint.sh" "${STAGE}/"
docker build -t "${IMAGE}" -f "${STAGE}/Dockerfile" "${STAGE}"
