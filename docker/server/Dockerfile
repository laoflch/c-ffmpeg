# c-ffmpeg REST 推流服务镜像
#
# 与 docker/push（一次性推流容器）区分：
#   - 里面装的是 PushStreamServer，常驻进程，对外提供 HTTP 接口；
#   - 容器不随任务结束销毁，重启策略由 docker run 决定；
#   - 推流任务在服务进程内部的线程中运行，任务进度通过 REST 接口查询。
#
# 约定：
#   - FFmpeg/libass/x264/x265 等运行时 so 由 docker/build.sh 从宿主机收集后拷进镜像 /opt/c-ffmpeg/lib；
#   - CUDA/NPP 相关 so 不打进镜像（NPP 11 由 docker/libcache 随 ldd 闭包带入），宿主机 CUDA 目录存在时挂载（默认 /usr/local/cuda → /opt/cuda）；
#   - GPU 驱动库（libcuda/libnvidia-encode 等）由 NVIDIA Container Toolkit 经 CDI 注入
#     （docker run --device nvidia.com/gpu=all，规格见 /etc/cdi/nvidia.yaml）。
#   - 服务无状态：不挂载媒体目录、不做库扫描，输入一律走 http(s) 流式地址。
#
# 基础镜像需与宿主机 glibc 版本兼容：宿主机为 Debian forky/sid（glibc 2.42），
# 因此这里使用 debian:testing，免去 apt 安装、构建过程无需联网。
FROM debian:testing

ENV LANG=C.UTF-8 \
    XDG_CACHE_HOME=/tmp/.cache

WORKDIR /opt/c-ffmpeg

# 构建上下文由 docker/build.sh 生成：bin/ 为可执行文件，lib/ 为依赖 so
COPY bin/ /opt/c-ffmpeg/bin/
COPY lib/ /opt/c-ffmpeg/lib/
COPY share/ /opt/c-ffmpeg/share/
COPY entrypoint.sh /opt/c-ffmpeg/entrypoint.sh

RUN chmod 0755 /opt/c-ffmpeg/bin/PushStreamServer /opt/c-ffmpeg/entrypoint.sh

# REST 监听端口，实际由主机的 --network host 或 -p 决定
EXPOSE 8099

ENTRYPOINT ["/opt/c-ffmpeg/entrypoint.sh"]
CMD ["-p", "8099"]
