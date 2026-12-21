#!/bin/sh
# REST 推流服务容器入口：拼好动态库搜索路径后，把参数原样交给 PushStreamServer。
#
# 库搜索顺序：
#   1. /opt/c-ffmpeg/lib  镜像内自带的 FFmpeg/libass/x264/x265 等 so
#   2. /opt/cuda/lib64    挂载进来的 CUDA 运行时（NPP/OpenCL，硬编硬解依赖）
#   3. NVIDIA Container Toolkit 经 CDI 注入到 /usr/lib/x86_64-linux-gnu 的驱动库
set -e

LD_LIBRARY_PATH="/opt/c-ffmpeg/lib:/opt/c-ffmpeg/bin:/opt/cuda/lib64:/opt/cuda/targets/x86_64-linux/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH

exec /opt/c-ffmpeg/bin/PushStreamServer "$@"
