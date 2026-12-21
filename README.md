# c-ffmpeg

c-ffmpeg 是基于 FFmpeg 封装的流处理函数库，用于给 Go、Java 等其它语言提供类似 ffmpeg 命令的推流能力：

- 拉取视频流（流媒体或本地文件），通过 RTSP 推送到直播服务器；
- 解析多种字幕（ASS/SRT/PGS），把字幕硬编进画面；
- 支持外挂 Logo，并可周期性淡入淡出；
- 支持 NVIDIA CUDA 硬解/硬编（`if_hw=true`），也支持纯 CPU 编解码（`if_hw=false`）；
- 音频、视频分别在线程中解码/编码/推流，互不阻塞；
- 支持播放控制：快进、快退、暂停、继续、取消；
- 支持任务内热切换（`hot_switch:true`，独立监督线程/代管线）：运行中切换音轨、外挂/内嵌字幕、Logo 显示与替换，并从旧进度关键帧续播；普通任务仍走原管线，不受影响；
- 提供 REST 服务：推流任务、任务热切换，以及**无状态**的三层视频指纹生成与批量比对。

## 目录结构

| 文件 | 说明 |
| --- | --- |
| `avlaoflch/complex_filter.c/.h` | 公共基础：输入/输出流管理、编解码上下文、音频滤镜、时间戳归一化、资源释放；`init_ass()` 支持 http(s) 直链字幕 |
| `avlaoflch/subtitle.c/.h` | 字幕解析、libass 渲染与图像 overlay |
| `avlaoflch/push_stream_cuda_thread.c/.h` | 音视频分线程推流管线；`if_hw` 决定走 CUDA 还是 CPU |
| `avlaoflch/push_stream_thread.c/.h` | CPU 推流入口（`if_hw=false`）与 CPU 视频处理线程 |
| `avlaoflch/push_stream_cuda_thread_m.c` | `PushStreamCudaThread` 可执行文件入口 |
| `avlaoflch/push_stream_thread_m.c` | `PushStreamThread` 可执行文件入口 |
| `avlaoflch/push_stream_main.c` | `PushStream` 统一入口，`-c/--cuda` 切换硬件加速 |
| `avlaoflch/push_stream_server.c` | `PushStreamServer` 入口：基于 Mongoose 的 REST 服务（推流 + 热切换 + 无状态指纹） |
| `avlaoflch/hot_switch.c/.h` | 热切换监督线程与代管线实现（`hot_switch:true` 任务专用，与旧推流路径隔离） |
| `avlaoflch/fingerprint.c/.h` | 三层媒体指纹（L1 文件级 / L2 码流级 / L3 画面级）、JSON Lines 索引、相似度判定 |
| `avlaoflch/s3_fetch.c/.h` | S3/HTTP 远程资源下载：SigV4 签名、HTTPS、临时文件落地（仅 `PushStreamServer` 使用） |
| `avlaoflch/version.h` | 全项目统一版本号（`AVLAOFLCH_VERSION`），改这一处即可同步所有可执行文件与 REST 接口 |
| `avlaoflch/third_party/mongoose/` | 内置 Mongoose 7.23 单文件源码（HTTP 服务） |
| `docker/push/` | 一次性推流容器：`PushStream` + Dockerfile/入口/启动脚本 |
| `docker/server/` | REST 服务容器：`PushStreamServer` + Dockerfile/入口/启动脚本 |

## 编译和安装

依赖 FFmpeg 5.x 开发库、libass、libx264/libx265（可选 libfdk_aac）；CUDA 版本还需 NVIDIA 驱动与 CUDA 运行时；`PushStreamServer` 还需要 OpenSSL（`libssl`/`libcrypto`，用于 S3 签名与 HTTPS）。

```shell
cmake -S . -B build
cmake --build build -j
```

构建产物位于 `build/avlaoflch/`：

- `libavlaoflch.so`：推流函数库；
- `PushStream`：统一入口，默认 CPU，`-c/--cuda` 启用硬件加速；
- `PushStreamThread`：仅 CPU 编解码推流示例；
- `PushStreamCudaThread`：仅 CUDA 硬解硬编推流示例；
- `PushStreamServer`：REST 服务（推流任务 + 无状态视频指纹），每个任务独立线程，支持进度查询与取消。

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
| `input` | 输入媒体来源：本地文件路径（如 `.mkv`/`.mp4`），或 `http(s)://`/`rtsp://`/`rtmp://`/`udp://` 等 libavformat 原生流式地址 |
| `subtitle` | 外挂字幕文件路径（`.ass`/`.srt`），也接受 `http(s)://` 直链（整份读进内存后 `ass_read_memory`，不落盘）；UTF-16LE/BE（带 BOM）的 .ass 会先转 UTF-8 再交 libass；传 `""` 表示不加载外挂字幕 |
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
| `c-ffmpeg-server:latest`      | REST 服务容器（`PushStreamServer`）   | `docker/server/`   | `./docker/build.sh server` |

两个镜像共用 `docker/build.sh` 收集依赖，仅可执行文件与 Dockerfile 不同。服务镜像以无状态模式启动，只按请求算指纹并返回，不保存任何记录。

### 一次性推流容器

任务结束容器自动销毁（`docker run --rm`）。

```shell
# 构建镜像（需先编译出 build/avlaoflch/PushStream）
./docker/build.sh push

# 启动一次推流任务：容器退出即销毁
./docker/push/run.sh -c /path/movie.mkv /path/movie.ass rtsp://127.0.0.1:5544/live/test 0 1 -1
```

### REST 服务容器

服务容器常驻后台，推流与指纹任务都在服务进程内的独立线程中执行，通过 REST 接口创建、查询、取消。

```shell
# 构建镜像（需先编译出 build/avlaoflch/PushStreamServer）
./docker/build.sh server

# 启动常驻服务：默认容器名 c-ffmpeg-server，端口 8099
./docker/server/run.sh

# 之后按下面的 REST 接口调用 localhost:8099
docker logs -f c-ffmpeg-server          # 查看服务日志
docker stop c-ffmpeg-server             # 停止服务
```

指纹服务按无状态设计：**不挂载媒体目录、不做库扫描**。容器只带服务本体与运行时，输入一律通过 `http(s)` 流式地址传进来；需要在本机自备文件时，自行额外挂卷到容器内对应绝对路径。

镜像约定：

- FFmpeg/libass/x264/x265 等运行时 so 由 `build.sh` 从宿主机 `ldd` 闭包收集，拷进镜像 `/opt/c-ffmpeg/lib`；
- CUDA/NPP 不打进镜像（NPP 例外：`docker/libcache` 里的 NPP 11 会随 `ldd` 闭包进镜像），宿主机 CUDA 目录存在时只读挂载到容器 `/opt/cuda`（`CUDA_ROOT`，默认 `/usr/local/cuda`，不存在则跳过）；
- `/dev/nvidia*` 与 `libcuda`/`libnvidia-encode` 由 NVIDIA Container Toolkit 经 CDI 注入（`--device nvidia.com/gpu=all` + `NVIDIA_DRIVER_CAPABILITIES=all`）；CDI 规格由 `nvidia-ctk cdi generate` 生成到 `/etc/cdi/nvidia.yaml`，驱动升级后重跑一次即可；
- 字体目录 `/usr/share/fonts`、`/etc/fonts` 只读挂载，供字幕渲染使用；
- 基础镜像为 `debian:testing`，与宿主机 glibc 对齐，构建过程不需要联网。

容器使用 `--network host` 与宿主同网络，`rtsp://127.0.0.1:5544/...` 可直接推到本机 lalserver。`docker stop c-ffmpeg-server` 结束服务，进程内所有推流/指纹任务随之终止。

## REST 服务（PushStreamServer）

`PushStreamServer` 基于 Mongoose 提供 HTTP 接口，分两块能力：推流任务、无状态视频指纹（含批量比对）。服务不维护任何媒体索引，指纹算完即返回、取走即释放。

### 启动参数

```shell
LD_LIBRARY_PATH=/workspace/ffmpeg/lib ./build/avlaoflch/PushStreamServer -p 8099
```

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `-p, --port PORT` | `8099` | 监听端口，`0.0.0.0` |
| `--l2-sample-ms MS` | `15000` | L2 码流指纹每段采样时长，共 3 段；`0` 表示全量逐包哈希 |
| `--s3-endpoint URL` | AWS | 自建 S3/MinIO 地址（path-style），如 `http://127.0.0.1:9000` |
| `--s3-region REGION` | `us-east-1` | S3 区域 |
| `--s3-access-key KEY` | — | Access Key |
| `--s3-secret-key SECRET` | — | Secret Key |
| `--s3-session-token TOKEN` | — | 临时凭证 token |
| `--s3-insecure` | 关 | 跳过 HTTPS 证书校验（自签名 MinIO） |
| `-h, --help` | — | 打印帮助并退出 |

### 接口一览

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/api/v1/health` | 健康检查：`status/version/tasks/uptime_seconds` |
| POST | `/api/v1/tasks` | 创建推流任务 |
| GET | `/api/v1/tasks` | 任务列表 |
| GET | `/api/v1/tasks/{id}` | 任务详情与推流进度 |
| POST/DELETE | `/api/v1/tasks/{id}/cancel`、`/api/v1/tasks/{id}` | 取消任务 |
| GET | `/api/v1/tasks/{id}/tracks` | 查询热切换任务的轨道探测结果与当前音轨/字幕/Logo 状态 |
| POST | `/api/v1/tasks/{id}/tracks` | 运行中切换音轨/字幕（`audio_index`/`subtitle_index`/`subtitle`/`subtitle_charenc`） |
| PUT/POST | `/api/v1/tasks/{id}/logo` | 运行中替换/隐藏/恢复 Logo（`logo`/`visible`） |
| POST | `/api/v1/fingerprints` | 单文件指纹（`input` 必填，`level` 1~3，默认 3） |
| GET | `/api/v1/fingerprints` | 指纹任务列表 |
| GET | `/api/v1/fingerprints/{id}` | 取结果；取完即释放 |
| POST/DELETE | `/api/v1/fingerprints/{id}/cancel`、`/api/v1/fingerprints/{id}` | 取消指纹任务 |
| POST | `/api/v1/fingerprints/compare` | 批量比对（`inputs` 数组，最多 32 个） |
| GET | `/api/v1/fingerprints/compare/{id}` | 取批量结果；取完即释放 |
| POST/DELETE | `/api/v1/fingerprints/compare/{id}` | 取消比对任务 |

`state` 取值：`running`、`canceling`、`finished`、`failed`、`canceled`。服务不提供 `/api/v1/library/*` 等建库/去重接口，请求这类路径一律 410。

### 推流任务

```shell
# 创建任务（input/rtsp 必填；subtitle/logo 可选；cuda 默认 false）
curl -X POST localhost:8099/api/v1/tasks -H 'Content-Type: application/json' -d '{
  "input": "https://example.com/movie.mkv",
  "subtitle": "https://example.com/movie.ass",
  "rtsp": "rtsp://127.0.0.1:5544/live/test",
  "video_index": 0,
  "audio_index": 1,
  "subtitle_index": -1,
  "cuda": true
}'

# 创建任务：流式输入（远端 HLS 直连推流，不落盘）
curl -X POST localhost:8099/api/v1/tasks -H 'Content-Type: application/json' -d '{
  "input": "https://example.com/live/index.m3u8",
  "rtsp": "rtsp://127.0.0.1:5544/live/test",
  "video_index": 0,
  "audio_index": 1,
  "subtitle_index": -1
}'

# 创建可热切换任务（hot_switch:true；不传或 false 时完全走原普通任务路径）
curl -X POST localhost:8099/api/v1/tasks -H 'Content-Type: application/json' -d '{
  "input": "https://example.com/movie.mkv",
  "subtitle": "https://example.com/movie.ass",
  "rtsp": "rtsp://127.0.0.1:5544/live/test",
  "cuda": false,
  "hot_switch": true
}'

curl localhost:8099/api/v1/tasks          # 任务列表
curl localhost:8099/api/v1/tasks/1        # 单个任务详情
curl -X DELETE localhost:8099/api/v1/tasks/1   # 取消任务
curl localhost:8099/api/v1/health         # 健康检查
```

任务详情字段：`progress`、`position_ms`、`total_duration_ms`、`elapsed_ms`、`live`，结束时追加 `exit_code`；`logo` 省略时用内置默认 logo，`fade` 默认 `true`，淡入淡出参数默认 `duration_frames=480`、`interval_frames=2880`、`present_frames=1440`。

### 任务热切换（音轨 / 字幕 / Logo）

创建任务时传 `"hot_switch": true` 启用。服务端为该任务启动独立监督线程，按“代”启停推流管线；切换时先校验/准备新资源，再取消并回收旧代、以新参数启一代，并从旧代进度就近关键帧续播。**纯音轨切换**（新旧都启用音频，且采样率/声道与输出编码器一致）优先走**音频原地切换**：只替换音频滤镜图、解码器与音频工作线程，不重建视频/字幕/Logo 和 RTSP 输出会话，避免发布 TEARDOWN/ANNOUNCE 造成的约 1 秒断流；**纯字幕切换**同样优先走**字幕原地切换**：只替换字幕解码器与 libass/PGS 渲染上下文（外挂 ASS/SRT、内嵌文本/PGS、关闭字幕均支持），保持视频编码器和 RTSP 发布会话不变，避免 lalserver 旧订阅连接中途换源造成时间戳/POC 跳变和 HEVC 解码报错；**纯 Logo 切换**（替换图片或显示/隐藏）也优先走**Logo 原地切换**：主循环加载新 Logo 帧并原子替换，视频线程在下一帧前重建滤镜图以适配尺寸变化，视频编码器、输出封装和 RTSP 发布会话保持不变；音频、字幕、Logo 多项同时变化或任一原地切换失败时回退整代软重建。普通任务（未传 `hot_switch`）仍走原路径，二者互不影响。

```shell
# 查看可切换轨道（探测结果）与当前状态；probe_state=ready 后可用
curl localhost:8099/api/v1/tasks/1/tracks

# 切换音轨（audio_index 为输入流索引；-1 关闭音频）
curl -X POST localhost:8099/api/v1/tasks/1/tracks -H 'Content-Type: application/json' \
  -d '{"audio_index": 2}'

# 切换外挂字幕（subtitle 与 subtitle_index 互斥；subtitle_charenc 可选，默认 UTF-8）
curl -X POST localhost:8099/api/v1/tasks/1/tracks -H 'Content-Type: application/json' \
  -d '{"subtitle": "https://example.com/movie.srt", "subtitle_charenc": "UTF-8"}'

# 切到内嵌字幕流；subtitle_index=-1 关闭字幕
curl -X POST localhost:8099/api/v1/tasks/1/tracks -H 'Content-Type: application/json' \
  -d '{"subtitle_index": 3}'
curl -X POST localhost:8099/api/v1/tasks/1/tracks -H 'Content-Type: application/json' \
  -d '{"subtitle_index": -1}'

# 替换 / 隐藏 / 恢复 Logo（logo 传空串表示恢复内置默认 Logo；visible=false 隐藏）
curl -X PUT localhost:8099/api/v1/tasks/1/logo -H 'Content-Type: application/json' \
  -d '{"logo": "https://example.com/logo.png", "visible": true}'
curl -X PUT localhost:8099/api/v1/tasks/1/logo -H 'Content-Type: application/json' \
  -d '{"visible": false}'
```

返回码约定：`202` 已接受并开始切换；`400` 参数错误（如字段缺失、`subtitle` 与 `subtitle_index` 同时给出、`-2`/格式非法）；`404` 任务不存在；`409` 任务非热切换、非运行态、已有切换进行中或任务正在取消；切到不存在的轨道索引等准备失败会记入任务详情的 `last_switch`（`state=failed`），旧代继续推流。任务详情在 `hot_switch:true` 时额外返回 `switching`、`audio_index`、`subtitle`、`subtitle_index`、`subtitle_charenc`、`logo`、`logo_visible`、`tracks_probe`，以及 `last_switch{state,command,message,at}`。

说明：续播按最近关键帧对齐（重播/跳过不超过半个 GOP），因此整代重建切换瞬间进度可能有小幅回退或前跳；输入需支持 seek（本地文件或支持 `Range` 的 HTTP 源），不可 seek 的直播流会退化为从可定位点重新起流。纯音轨原地切换不重启输出会话，输入源位置连续，无需 seek。纯字幕、纯音轨、纯 Logo 原地切换成功时在 `last_switch.message` 中带 `applied(in-place)` 标记。控速器在输入停顿恢复后若偏离墙钟超过 5 秒会重新对齐基准，避免瞬时快进/突发补帧；成功原地切音频的任务在 `last_switch.message` 中带 `applied(in-place)` 标记。

服务默认不挂媒体目录，所以 `input`/`subtitle`/`logo` 优先用 `http(s)` 地址；确有本地文件时，需自行把所在目录挂进容器（路径保持绝对路径不变）。

任务上限 64 个。进度来自管线的 `pass_duration/total_duration`，HTTP 线程只做只读采样。

### 输入来源：只做流式读、流式推

`input` 支持两类来源，一律由 libavformat 边读边推，服务端**不做任何“下载到本地再推流”的中转**：

| 写法 | 说明 |
| --- | --- |
| `/path/to/x.mkv` | 本地文件；容器内必须可见（服务不挂媒体目录，需要自己挂卷） |
| `https://host/x.m3u8`、`rtsp://...`、`rtmp://...`、`udp://...` | 流式地址，直连 demux 后推流；无需挂载、无需落盘 |

白名单外的协议一律 400：`s3://` 需要 SDK 签名下载，`file`/`concat`/`subfile`/`pipe`/`crypto` 属于本地或拼装语义，都与“流式读流式推”冲突。`s3://` 想当输入用时，先签出 `http(s)` 预签名地址再传进来。

流式输入会自动追加打开参数：`rw_timeout=15s`、`reconnect=1`、`reconnect_streamed=1`、`reconnect_delay_max=5`、`probesize/analyzeduration=5s`，`rtsp://` 额外强制 `rtsp_transport=tcp`。本地文件保持原行为。

进度口径：拿不到总时长（直播/未知）时任务详情返回 `"live":true`、`"total_duration_ms":-1`，`progress` 恒 0，进度只能看 `elapsed_ms`（墙钟）与 `position_ms`（已推位置）；点播文件（本地或 http 直链）`live:false`，`progress` 正常递增。普通任务的快进/快退仍未实现（管线内 `handle_seek` 路径是注释状态）；热切换任务的续播 seek 仅在其内部启用，流式源天然不可 seek。

`/api/v1/health` 返回 `version` 字段（当前 `0.1.0`）；`PushStream`、`PushStreamThread`、`PushStreamCudaThread`、`PushStreamServer` 的 `-h/--help` 首行同样带版本号。版本号统一定义在 `avlaoflch/version.h` 的 `AVLAOFLCH_VERSION`，只改这一处即可全局同步。

### 从 S3 获取字幕与 Logo

任务的 `subtitle`、`logo` 字段支持三种写法：

| 写法 | 说明 |
| --- | --- |
| `/path/to/x.ass` | 本地路径，容器内必须可见（需自行挂卷） |
| `s3://bucket/key` | 按 AWS SigV4 签名下载（需要凭证） |
| `http(s)://host/path` | 直接 GET，适用于预签名 URL 或公网可读对象（不签名） |

远程资源由 `s3_fetch` 先落到 `/tmp/ps_s3_*.ass|.png`，推流任务结束（含取消、失败）后自动删除。直接用 C 库或 CLI 跑 `PushStream` 时，`subtitle` 传 `http(s)` 地址则由 `init_ass()` 直接读进内存，不落临时文件。

- 配了 `--s3-endpoint` 时按 path-style 访问（`/bucket/key`），适配 MinIO 等自建服务；不配则按 `bucket.s3.<region>.amazonaws.com` 访问 AWS。
- 临时凭证可加 `--s3-session-token`；自签名 HTTPS 证书加 `--s3-insecure` 跳过校验。

容器里同样直接追加参数：

```shell
./docker/server/run.sh --s3-endpoint http://127.0.0.1:9000 \
    --s3-region us-east-1 --s3-access-key KEY --s3-secret-key SECRET
```

### 视频指纹（无状态）

三层指纹全部流式读取，不落地中转。输入只来自请求本身：`http(s)` 流式地址，或容器内可见的本地路径（服务不挂媒体目录）；`s3://` 不支持，先换预签名地址。

| 层级 | 算法 | 能判定什么 |
| --- | --- | --- |
| L1 文件级 | `size` + 首 4MB + 尾 4MB 的 sha256（`quick_hash`） | 同一个拷贝（改名/移动仍命中） |
| L2 码流级 | 视频流/音频流逐包 sha256，不解码（`video_hash`/`audio_hash` → `unique_key`） | 同一路码流，抗改名、抗换容器 |
| L3 画面级 | 20 个时间点抽样解码，dHash + aHash（`dhash`/`ahash`） | 同一部片子，抗压制/转码 |

`level` 决定算到哪一层：`1` 只算 L1，`2` 算 L1+L2，`3` 算全三层（默认）。L2 在有总时长时默认走 3 段 × 15s 采样（`stream_sampled=1`），避免 http 源把整片再传一遍；`--l2-sample-ms 0` 改为全量逐包。L3 判定规则：单点 64 位汉明距离 ≤12，且至少 70% 采样点相似，才算同片。

```shell
# 发起单文件指纹（202，异步执行）
curl -X POST localhost:8099/api/v1/fingerprints -H 'Content-Type: application/json' -d '{
  "input": "https://example.com/movie.mkv",
  "level": 3
}'
# => {"id":1,"state":"running","level":3}

# 取结果（finished 后带完整 fingerprint 对象）
curl localhost:8099/api/v1/fingerprints/1

curl localhost:8099/api/v1/fingerprints          # 任务列表
curl -X POST localhost:8099/api/v1/fingerprints/1/cancel   # 取消
```

指纹对象字段：

```json
{
  "path": "https://example.com/movie.mkv",
  "size": 8123456789, "mtime": 0,
  "quick_hash": "…", "video_hash": "…", "audio_hash": "…", "unique_key": "…",
  "vcodec": "h264", "acodec": "aac",
  "width": 1920, "height": 1080, "fps": 23.976,
  "duration_ms": 7200000, "packets_v": 172800, "packets_a": 337500,
  "video_stream_index": 0, "audio_stream_index": 1, "stream_sampled": 1,
  "phash_n": 20, "dhash": [1234567890123456789, …], "ahash": [ … ],
  "level": 3, "elapsed_ms": 1834, "error": ""
}
```

**无状态**：指纹结果只按本次请求返回、取走即释放，服务端不建索引、不做目录扫描、不保存任何历史记录；调用方自行保存 `unique_key`/`dhash`/`ahash` 做后续比对。`/api/v1/library/*` 不属于本服务，请求一律返回 410。

### 批量比对

一次提交多个输入，服务端逐个算指纹后按 `id` 一次性取回全部记录，供调用方在本地两两比对；同样不写索引、取走即释放。

```shell
curl -X POST localhost:8099/api/v1/fingerprints/compare \
  -H 'Content-Type: application/json' -d '{
    "inputs": ["https://example.com/a.mkv", "https://example.com/b.mp4",
               "https://example.com/c.ts"],
    "level": 3
  }'
# => {"id":1,"state":"running","total":3,"level":3}

curl localhost:8099/api/v1/fingerprints/compare/1
# => {"id":1,"state":"finished","total":3,"done":3,"failed":0,"items":[ {指纹对象}, … ]}
```

`items` 与单个指纹的字段一致，顺序即 `inputs` 顺序；取走后任务释放。

并发上限：指纹任务 32 个、批量比对任务 4 个（单批最多 32 个输入）、推流任务 64 个；服务不保留任何算完的结果。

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
| subtitle_file_path       | char*                  | ""         | 外挂字幕文件地址（本地路径或 http(s) 直链） |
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
- **指纹流式**：三层指纹都从 `AVFormatContext` 顺读，L1 用 `avio` 直接读首尾各 4MB，L2 只哈希压缩包不做解码，L3 只解 20 个抽样点，因此 http 源不会整片下载。
- **无状态**：指纹只随请求计算并返回，取走即释放；服务既不挂媒体目录，也不做目录扫描与索引，避免退化成隐形的媒体数据库。
</content>
