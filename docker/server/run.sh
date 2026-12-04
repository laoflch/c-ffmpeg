#!/usr/bin/env bash
# 启动常驻的 REST 推流服务容器（区别于 docker/push/run.sh 的一次性推流容器）。
#
# 容器后台常驻、端口 8099 对外服务；推流任务通过 REST 接口创建，
# 任务输入文件的绝对路径必须在容器内可见，因此下面把媒体目录按原路径只读挂载。
#
# 用法：./docker/server/run.sh [额外的 PushStreamServer 参数...]
#
# 例如接入自建 MinIO：
#   ./docker/server/run.sh --s3-endpoint http://127.0.0.1:9000 \
#       --s3-region us-east-1 --s3-access-key KEY --s3-secret-key SECRET
#
# 环境变量：
#   IMAGE       镜像名，默认 c-ffmpeg-server:latest
#   NAME        容器名，默认 c-ffmpeg-server
#   PORT        服务端口，默认 8099
#   CUDA_ROOT   宿主机 CUDA 目录，默认 /usr/local/cuda-11.8（只读挂载到容器 /opt/cuda）
#   MEDIA_ROOTS 需要挂进容器的媒体根目录，空格分隔，默认 "/media /workspace"
set -euo pipefail

IMAGE="${IMAGE:-c-ffmpeg-server:latest}"
NAME="${NAME:-c-ffmpeg-server}"
PORT="${PORT:-8099}"
CUDA_ROOT="${CUDA_ROOT:-/usr/local/cuda-11.8}"
MEDIA_ROOTS="${MEDIA_ROOTS:-/media /workspace}"

MOUNTS=()
for root in ${MEDIA_ROOTS}; do
    [ -d "${root}" ] && MOUNTS+=(-v "${root}:${root}:ro")
done

exec docker run -d \
    --name "${NAME}" \
    --restart unless-stopped \
    --gpus all \
    --network host \
    -e NVIDIA_DRIVER_CAPABILITIES=all \
    -v "${CUDA_ROOT}:/opt/cuda:ro" \
    -v /usr/share/fonts:/usr/share/fonts:ro \
    -v /etc/fonts:/etc/fonts:ro \
    -v /etc/ssl/certs:/etc/ssl/certs:ro \
    "${MOUNTS[@]+"${MOUNTS[@]}"}" \
    "${IMAGE}" -p "${PORT}" "$@"
