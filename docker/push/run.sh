#!/usr/bin/env bash
# 启动一次推流任务：创建容器 → 运行 PushStream → 任务结束后容器自动销毁。
#
# 用法（参数与 PushStream 完全一致，-c/--cuda 位置不限）：
#   ./docker/run.sh [-c|--cuda] <input> <subtitle> <rtsp_url> <video_index> <audio_index> <subtitle_index> [logo.png]
#
# 环境变量：
#   IMAGE      镜像名，默认 c-ffmpeg:latest
#   CUDA_ROOT  宿主机 CUDA 目录，默认 /usr/local/cuda-11.8（只读挂载到容器 /opt/cuda）
set -euo pipefail

IMAGE="${IMAGE:-c-ffmpeg:latest}"
CUDA_ROOT="${CUDA_ROOT:-/usr/local/cuda-11.8}"

if [ "$#" -eq 0 ]; then
    sed -n '2,12p' "$0"
    exit 1
fi

# 输入媒体、外挂字幕、Logo 等本地文件按原绝对路径只读挂载，容器内路径保持不变
MOUNTS=()
for arg in "$@"; do
    case "${arg}" in
        /*) [ -e "${arg}" ] && MOUNTS+=(-v "$(readlink -f "${arg}")":"$(readlink -f "${arg}")":ro) ;;
    esac
done

# 未显式传 logo 时，程序会用内置默认路径，这里保证它在容器内可见
DEFAULT_LOGO="/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png"
if [ -e "${DEFAULT_LOGO}" ]; then
    MOUNTS+=(-v "${DEFAULT_LOGO}:${DEFAULT_LOGO}:ro")
fi

exec docker run --rm \
    --name "c-ffmpeg-$(date +%Y%m%d%H%M%S)-$$" \
    --device nvidia.com/gpu=all \
    --network host \
    -e NVIDIA_DRIVER_CAPABILITIES=all \
    -v "${CUDA_ROOT}:/opt/cuda:ro" \
    -v /usr/share/fonts:/usr/share/fonts:ro \
    -v /etc/fonts:/etc/fonts:ro \
    "${MOUNTS[@]+"${MOUNTS[@]}"}" \
    "${IMAGE}" "$@"
