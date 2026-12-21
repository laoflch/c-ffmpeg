#!/usr/bin/env bash
# 启动常驻的 REST 推流 / 指纹服务容器（区别于 docker/push/run.sh 的一次性推流容器）。
#
# 容器后台常驻、端口 8099 对外服务。推流与指纹的输入一律通过 http(s) 流式地址
# 传进来；本服务按无状态设计，不挂载媒体目录。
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
#   CUDA_ROOT   宿主机 CUDA 目录，默认 /usr/local/cuda（存在时只读挂载到容器 /opt/cuda）
set -euo pipefail

IMAGE="${IMAGE:-c-ffmpeg-server:latest}"
NAME="${NAME:-c-ffmpeg-server}"
PORT="${PORT:-8099}"
CUDA_ROOT="${CUDA_ROOT:-/usr/local/cuda}"

mounts=()
if [ -d "${CUDA_ROOT}" ]; then
    mounts=(-v "${CUDA_ROOT}:/opt/cuda:ro")
else
    echo ">> 未找到 CUDA_ROOT=${CUDA_ROOT}，跳过 CUDA 运行时挂载（镜像内已带 NPP 依赖）" >&2
fi

exec docker run -d \
    --name "${NAME}" \
    --restart unless-stopped \
    --device nvidia.com/gpu=all \
    --network host \
    -e NVIDIA_DRIVER_CAPABILITIES=all \
    "${mounts[@]}" \
    -v /usr/share/fonts:/usr/share/fonts:ro \
    -v /etc/fonts:/etc/fonts:ro \
    -v /etc/ssl/certs:/etc/ssl/certs:ro \
    "${IMAGE}" -p "${PORT}" "$@"
