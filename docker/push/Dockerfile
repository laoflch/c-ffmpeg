# c-ffmpeg 推流镜像
#
# 约定：
#   - FFmpeg/libass/x264/x265 等运行时 so 由 build.sh 从宿主机收集后拷进镜像 /opt/c-ffmpeg/lib；
#   - CUDA/NPP 相关 so 不打进镜像，运行时挂载宿主机 CUDA 目录（默认 /usr/local/cuda-11.8 → /opt/cuda）；
#   - GPU 驱动库（libcuda/libnvidia-encode 等）由 NVIDIA Container Toolkit 经 CDI 注入（docker run --device nvidia.com/gpu=all）。
#
# 基础镜像需与宿主机 glibc 版本兼容：宿主机为 Debian forky/sid（glibc 2.42），
# 因此这里使用 debian:testing，免去 apt 安装、构建过程无需联网。
FROM debian:testing

ENV LANG=C.UTF-8 \
    XDG_CACHE_HOME=/tmp/.cache

WORKDIR /opt/c-ffmpeg

# 构建上下文由 build.sh 生成：bin/ 为可执行文件，lib/ 为依赖 so
COPY bin/ /opt/c-ffmpeg/bin/
COPY lib/ /opt/c-ffmpeg/lib/
COPY entrypoint.sh /opt/c-ffmpeg/entrypoint.sh

RUN chmod 0755 /opt/c-ffmpeg/bin/PushStream /opt/c-ffmpeg/entrypoint.sh

ENTRYPOINT ["/opt/c-ffmpeg/entrypoint.sh"]
CMD ["-h"]
