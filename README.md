# c-ffmpeg

c-ffmpeg 是基于 FFmpeg 封装的流处理函数库，用于给 Go、Java 等其它语言提供类似 ffmpeg 命令的推流能力：

- 拉取视频流（流媒体或本地文件），通过 RTSP 推送到直播服务器；
- 解析多种字幕（ASS/SRT/PGS），把字幕硬编进画面；
- 支持外挂 Logo，并可周期性淡入淡出；
- 支持 NVIDIA CUDA 硬解/硬编（`if_hw=true`），也支持纯 CPU 编解码（`if_hw=false`）；
- 音频、视频分别在线程中解码/编码/推流，互不阻塞；
- 支持播放控制：快进、快退、暂停、继续、取消。

## 目录结构

| 文件 | 说明 |
| --- | --- |
| `avlaoflch/complex_filter.c/.h` | 公共基础：输入/输出流管理、编解码上下文、音频滤镜、时间戳归一化、资源释放 |
| `avlaoflch/subtitle.c/.h` | 字幕解析、libass 渲染与图像 overlay |
| `avlaoflch/push_stream_cuda_thread.c/.h` | 音视频分线程推流管线；`if_hw` 决定走 CUDA 还是 CPU |
| `avlaoflch/push_stream_thread.c/.h` | CPU 推流入口（`if_hw=false`）与 CPU 视频处理线程 |
| `avlaoflch/push_stream_cuda_thread_m.c` | `PushStreamCudaThread` 可执行文件入口 |
| `avlaoflch/push_stream_thread_m.c` | `PushStreamThread` 可执行文件入口 |
| `avlaoflch/push_stream_main.c` | `PushStream` 统一入口，`-c/--cuda` 切换硬件加速 |
| `avlaoflch/push_stream_server.c` | `PushStreamServer` 入口：基于 Mongoose 的 REST 推流服务 |
| `avlaoflch/third_party/mongoose/` | 内置 Mongoose 7.23 单文件源码（HTTP 服务） |
| `docker/push/` | 一次性推流容器：`PushStream` + Dockerfile/入口/启动脚本 |
| `docker/server/` | REST 推流服务容器：`PushStreamServer` + Dockerfile/入口/启动脚本 |

## 编译和安装

依赖 FFmpeg 5.x 开发库、libass、libx264/libx265（可选 libfdk_aac）；CUDA 版本还需 NVIDIA 驱动与 CUDA 运行时。

```shell
cmake -S . -B build
cmake --build build -j
```

构建产物位于 `build/avlaoflch/`：

- `libavlaoflch.so`：推流函数库；
- `PushStream`：统一入口，默认 CPU，`-c/--cuda` 启用硬件加速；
- `PushStreamThread`：仅 CPU 编解码推流示例；
- `PushStreamCudaThread`：仅 CUDA 硬解硬编推流示例；
- `PushStreamServer`：REST 推流服务，每个推流任务独立线程，支持进度查询与取消。

## 运行

推荐通过仓库 `bin/` 下的 wrapper 运行，它们只为当前进程设置库路径，不会污染全局环境：

```shell
./bin/PushStream -h
./bin/PushStream     /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0
./bin/PushStreamThread     /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0
./bin/PushStreamCudaThread /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0
```

也可以手动内联设置后直接运行构建产物：

```shell
LD_LIBRARY_PATH=/workspace/ffmpeg/lib:/workspace/ffmpeg/ffmpeg_docker/FFmpeg \
    ./build/avlaoflch/PushStream ...
```

注意不要把 `/workspace/ffmpeg/lib` 加入全局 `LD_LIBRARY_PATH`：其中的 `libavfilter.so.7` 是 CUDA 9.1 编译版，会让 `/workspace/ffmpeg/bin` 下的 `ffmpeg`/`ffplay` 因缺少 `libnppig.so.9.1` 而无法启动。

推荐使用统一入口，通过 `-c/--cuda` 选择是否启用硬件加速：

```shell
PushStream  [-c|--cuda] <input> <subtitle> <rtsp_url> <video_index> <audio_index> <subtitle_index> [logo.png]
```

原有的专用入口仍然可用，参数与统一入口一致，但固定编解码方式：

```shell
PushStreamThread      <input> <subtitle> <rtsp_url> <video_index> <audio_index> <subtitle_index> [logo.png]
PushStreamCudaThread  <input> <subtitle> <rtsp_url> <video_index> <audio_index> <subtitle_index> [logo.png]
```

加 `-h` 或 `--help` 可查看完整参数说明：

```shell
./build/avlaoflch/PushStream -h
```

| 参数 | 说明 |
| --- | --- |
| `input` | 输入媒体文件路径（如 `.mkv`/`.mp4`） |
| `subtitle` | 外挂字幕文件路径（`.ass`/`.srt`），传 `""` 表示不加载外挂字幕 |
| `rtsp_url` | RTSP 推流地址，如 `rtsp://127.0.0.1:5544/live/test` |
| `video_index` | 视频流索引（`ffprobe` 输出的 `index`） |
| `audio_index` | 音频流索引 |
| `subtitle_index` | 内嵌字幕流索引，`-1` 表示不读取内嵌字幕 |
| `logo.png` | Logo 图片路径，可选；省略时使用默认 logo |

例：

```shell
# 统一入口：CPU 软解软编
./build/avlaoflch/PushStream \
    /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0

# 统一入口：CUDA 硬解硬编（选项位置不限）
./build/avlaoflch/PushStream \
    /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0 -c

# 专用入口
./build/avlaoflch/PushStreamThread \
    /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0 \
    /path/logo.png

./build/avlaoflch/PushStreamCudaThread \
    /path/movie.mp4 /path/movie.ass rtsp://127.0.0.1/live/test 0 0 0
```

三个入口共享同一套分线程管线，差别只在 `if_hw`：`PushStream` 由 `-c/--cuda` 决定，`PushStreamThread` 固定为 `false`，`PushStreamCudaThread` 固定为 `true`。开启硬件加速时输出 H.265（NVENC），CPU 模式输出 H.264（x264）。

## 容器化运行

镜像分为两个，各自独立，互不影响：

| 镜像                          | 内容                                  | Dockerfile         | 构建                      |
| ----------------------------- | ------------------------------------- | ------------------ | ------------------------- |
| `c-ffmpeg:latest`             | 一次性推流容器（`PushStream`）        | `docker/push/`     | `./docker/build.sh push`  |
| `c-ffmpeg-server:latest`      | REST 推流服务容器（`PushStreamServer`） | `docker/server/`   | `./docker/build.sh server` |

两个镜像共用 `docker/build.sh` 收集依赖，仅可执行文件与 Dockerfile 不同。

### 一次性推流容器

任务结束容器自动销毁（`docker run --rm`）。

```shell
# 构建镜像（需先编译出 build/avlaoflch/PushStream）
./docker/build.sh push

# 启动一次推流任务：容器退出即销毁
./docker/push/run.sh -c /path/movie.mkv /path/movie.ass rtsp://127.0.0.1:5544/live/test 0 1 -1
```

### REST 推流服务容器

服务容器常驻后台，推流任务在服务进程内的线程中执行，通过 REST 接口创建、查询、取消。

```shell
# 构建镜像（需先编译出 build/avlaoflch/PushStreamServer）
./docker/build.sh server

# 启动常驻服务：默认容器名 c-ffmpeg-server，端口 8099
./docker/server/run.sh

# 之后按上面的 REST 接口调用 localhost:8099
docker logs -f c-ffmpeg-server          # 查看服务日志
docker stop c-ffmpeg-server             # 停止服务
```

`docker/server/run.sh` 会把媒体目录（`MEDIA_ROOTS`，默认 `/media`、`/workspace`）按原绝对路径只读挂进容器，因此创建任务时的 `input`/`subtitle`/`logo` 路径在容器内必须真实存在。

镜像约定：

- FFmpeg/libass/x264/x265 等运行时 so 由 `build.sh` 从宿主机 `ldd` 闭包收集，拷进镜像 `/opt/c-ffmpeg/lib`；
- CUDA/NPP 不打进镜像，运行时把宿主机 CUDA 目录只读挂载到容器 `/opt/cuda`（`CUDA_ROOT`，默认 `/usr/local/cuda-11.8`）；
- `/dev/nvidia*` 与 `libcuda`/`libnvidia-encode` 由 nvidia-container-runtime 注入（`--gpus all` + `NVIDIA_DRIVER_CAPABILITIES=all`）；
- 输入媒体、外挂字幕、Logo 按原绝对路径只读挂载，容器内路径不变；字体目录 `/usr/share/fonts`、`/etc/fonts` 同样只读挂载；
- 基础镜像为 `debian:testing`，与宿主机 glibc 对齐，构建过程不需要联网。

容器使用 `--network host` 与宿主同网络，`rtsp://127.0.0.1:5544/...` 可直接推到本机 lalserver。任务卡住时用 `docker stop <容器名>` 结束，`--rm` 会自动清理。

## REST 推流服务

`PushStreamServer` 基于 Mongoose 提供 HTTP 接口，创建任务时在独立线程中执行推流，并可通过接口查询进度、取消任务：

```shell
# -p 指定监听端口，默认 8099
LD_LIBRARY_PATH=/workspace/ffmpeg/lib ./build/avlaoflch/PushStreamServer -p 8099

# 创建任务（input/rtsp 必填；subtitle/logo 可选；cuda 默认 false）
curl -X POST localhost:8099/api/v1/tasks -H 'Content-Type: application/json' -d '{
  "input": "/path/movie.mkv",
  "subtitle": "/path/movie.ass",
  "rtsp": "rtsp://127.0.0.1:5544/live/test",
  "video_index": 0,
  "audio_index": 1,
  "subtitle_index": -1,
  "cuda": true
}'

curl localhost:8099/api/v1/tasks          # 任务列表
curl localhost:8099/api/v1/tasks/1        # 单个任务详情（progress/position_ms/total_duration_ms/elapsed_ms）
curl -X DELETE localhost:8099/api/v1/tasks/1   # 取消任务
curl localhost:8099/api/v1/health         # 健康检查
```

`state` 取值：`running`、`canceling`、`finished`、`failed`、`canceled`。进度来自管线的 `pass_duration/total_duration`，HTTP 线程只做只读采样。任务上限 64 个。

## 函数说明

库对外只保留两个推流接口，二者共用同一套音视频分线程管线，差别仅在 `if_hw`：

### push2rtsp_sub_logo_cuda_thread

CUDA 管线：视频帧在 GPU 内完成解码、Overlay（Logo + 字幕）与编码，避免帧在 GPU 与 CPU 之间来回拷贝，适合 4K/高帧率场景。传入 `if_hw=false` 时退化为 CPU 编解码。

### push2rtsp_sub_logo_thread

CPU 管线：解码后的帧下载到 CPU 完成 Overlay，再交给编码器，等价于 `push2rtsp_sub_logo_cuda_thread(..., if_hw=false, ...)` 的薄封装。

#### 参数

| **参数名**               | **类型**               | **默认值** | **说明** |
| ------------------------ | ---------------------- | ---------- | -------- |
| video_file_path          | char*                  | ""         | 视频文件或流的采集地址 |
| video_index              | int                    | 0          | 视频流索引 |
| audio_index              | int                    | 0          | 音频流索引 |
| subtitle_index           | int                    | 0          | 内嵌字幕流索引 |
| subtitle_file_path       | char*                  | ""         | 外挂字幕文件地址 |
| logo_frame               | AVFrame**              | NULL       | Logo 图像帧；成功接管后会被置为 NULL |
| rtsp_push_path           | char*                  | ""         | RTSP 推流地址 |
| if_hw                    | bool                   | true       | 是否使用 NVIDIA 硬解/硬编 |
| if_logo_fade             | bool                   | true       | Logo 是否周期淡入淡出 |
| duration_frames          | uint64_t               | 0          | Logo 淡入淡出持续帧数 |
| interval_frames          | uint64_t               | 0          | Logo 淡入淡出间隔帧数 |
| present_frames           | uint64_t               | 0          | Logo 完整显示的持续帧数 |
| task_handle_process_info | TaskHandleProcessInfo* | NULL       | 推流任务控制信息（暂停/seek/取消、字幕编码等） |

## 实现要点

- **时间戳统一**：`timestamp_init_input_stream()` 统一输入流起始 PTS/DTS（流 `start_time` 优先，回退容器 `start_time`）；`timestamp_normalize_frame()` 以首帧为基准把输出 PTS 归零。CPU 与 CUDA 两条线程共用。
- **资源管理**：`task_handle_process_info_alloc/free()` 成对管理任务上下文；队列中的残留 `AVPacket` 由 `av_thread_message_queue_set_free_func()` 统一回收；线程统一 `join`，输入/输出流、滤镜图、libass 上下文在 `end:` 分支集中释放。
- **去重**：所有重复的管线入口收敛到 `push_stream_cuda_thread.c`，`push_stream_thread.c` 只保留 CPU 入口与 CPU 视频线程。
