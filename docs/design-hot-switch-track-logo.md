# 任务热切换音轨 / 字幕 / Logo 改动方案（v1 草案）

> 目标：在不重启服务、不新建任务（任务 ID 不变）的前提下，对正在推流的任务动态切换
> 音轨、内嵌/外挂字幕，并支持更换或隐藏 Logo。本文先给路线、端点定义和线程内同步点，
> 不含最终代码实现。

## 1. 现状基线（代码位置）

| 环节 | 现状 | 位置 |
|---|---|---|
| 任务参数 | `video_index / audio_index / subtitle_index` 在 `POST /tasks` 时解析进 `push_task`，线程启动后不可变 | `push_stream_server.c:1742-1744` |
| 输入选择 | 打开输入后只把选中三路加入 `stream_mapping`，其余流 `continue` 跳过；解码器/重采样/编码上下文按选定流初始化一次 | `push_stream_thread.c:581-601` |
| 字幕 | 外挂 `init_ass()` / `init_subtitles()` 初始化时一次性载入 libass track；内嵌字幕挂 `subtitle_dec_ctx`；运行中无重载/换轨接口 | `complex_filter.c:3941`、`push_stream_thread.c:1907-1919` |
| Logo | 外部传入 `AVFrame**`，初始化时拷贝成 `filter_graph_des->logo_frame`；overlay 滤镜取该帧叠加 | `push_stream_thread.c:333-377`、`complex_filter.c:1650-1725` |
| 控制通道 | `TaskHandleProcessControl` 只有 `task_cancel / task_pause / seek_time`，无命令队列；服务端 `g_lock` 只保护任务表 | `complex_filter.h:428-444`、`push_stream_server.c:113` |
| 输出约束 | FLV/RTMP 封装只允许一路视频、一路音频；输出流与输入流按 `stream_mapping` 一一对应 | `push_stream_thread.c:581` 起 |

**结论**：当前所有轨道选择都是"任务创建时一次性固定"，管线内没有重选流、重开解码器、
重载字幕 track、替换 logo 帧的执行路径和同步点。

## 2. 路线选择

### 路线 A：线程内热切换（零断流）

- 解封装阶段把所有候选音频流（及可选字幕流）保持常驻解码，运行时只切换"送编码/送滤镜"的那一路。
- 音频：多路解码器 + 多路重采样常驻，切换时换输入；字幕：销毁旧 `AssContext` 重建 track，字幕 buffersrc 重连；Logo：双缓冲换帧。
- **优点**：观众侧无断流。
- **代价**：改动大——音频滤镜图/重采样链路要支持多输入热切换，CUDA 分支与 CPU 分支都要改；FLV 单路音频限制下，输出侧仍只能推一路。

### 路线 B：任务内软重建（短断点，推荐一期落地）

- 收到切换命令后，线程在安全边界排空当前队列、关闭当前解码器/滤镜/封装，按新索引/路径在**同一任务线程内**重建输入选择、字幕上下文、音频重采样与输出封装，复用同一 RTSP 推送路径。
- **优点**：复用现有初始化/销毁逻辑，改动集中、风险可控；任务 ID、API 形态对外不变。
- **代价**：切换瞬间有秒级以内的重建断点；直播源（不可 seek）会从最近位置重新起流。

### 路线 C：服务层换任务（兜底，不算热切换）

cancel 旧任务 → 新建任务。作为一期未覆盖场景的兜底行为保留，不进入本方案端点。

**分期建议**：一期走 **B + Logo 在线双缓冲替换**（Logo 不重建管线，可做到无断点）；
二期再评估 **A** 的多解码器常驻与滤镜图动态重连。

## 3. 端点定义

基础约定：路径前缀 `/api/v1`；JSON 编码；命令类端点返回 `202 Accepted`，最终结果通过任务详情回读。

### 3.1 列出可用轨道与当前选择

```
GET /api/v1/tasks/{id}/tracks
```

响应（探测到的流清单 + 当前选中项）：

```json
{
  "id": 3,
  "input": "http://.../movie.mkv",
  "current": { "audio_index": 0, "subtitle_index": -1, "subtitle": "", "logo": "/opt/.../logo.png", "logo_visible": true },
  "streams": {
    "video": [ { "index": 0, "codec": "hevc", "width": 3840, "height": 2160, "language": "und" } ],
    "audio": [
      { "index": 1, "codec": "aac", "language": "chi", "channels": 2, "sample_rate": 48000, "title": "普通话" },
      { "index": 2, "codec": "ac3", "language": "eng", "channels": 6, "sample_rate": 48000, "title": "English" }
    ],
    "subtitle": [
      { "index": 3, "codec": "subrip", "language": "chi", "title": "简体" }
    ]
  }
}
```

- 探测可在任务线程启动后回填到任务结构（复用 `ifmt_ctx->streams` 元数据），避免服务端重复打开输入。
- 任务结束/失败时该清单返回空数组。

### 3.2 切换音轨 / 字幕

```
POST /api/v1/tasks/{id}/tracks
Content-Type: application/json
```

请求体（字段全部可选；缺省表示该项不改；显式传关闭值才关闭）：

```json
{
  "audio_index": 1,
  "subtitle_index": -1,
  "subtitle": "http://127.0.0.1:28082/images/subtitle/movie/1296736/movie.srt",
  "subtitle_charenc": "UTF-8"
}
```

| 字段 | 类型 | 含义 |
|---|---|---|
| `audio_index` | int | 切换到的内嵌音轨索引；`-1` 关闭音频；不传则不改 |
| `subtitle_index` | int | 切换到的内嵌字幕轨索引；`-1` 关闭内嵌字幕；不传则不改 |
| `subtitle` | string | 外挂字幕 URL/本地路径（`.ass` / `.srt`）；`""` 关闭外挂字幕；与 `subtitle_index` 互斥（同时传时报 400） |
| `subtitle_charenc` | string | 字幕编码，默认 `UTF-8`，透传给 `sub_charenc` |

响应：

```json
{ "id": 3, "accepted": true, "state": "switching" }
```

失败（索引越界、字幕下载失败、格式不支持）在 `GET /tasks/{id}` 的 `last_switch` 中回读，
不影响正在运行的旧轨。

### 3.3 更换 / 隐藏 Logo

```
PUT /api/v1/tasks/{id}/logo
Content-Type: application/json
```

```json
{ "logo": "http://.../new-logo.png", "visible": true }
```

| 字段 | 类型 | 含义 |
|---|---|---|
| `logo` | string | 新 logo 图片 URL/路径（PNG/JPEG）；`""` 表示恢复默认内置 logo |
| `visible` | bool | `false` 隐藏 logo；`true` 恢复显示 |

Logo 走在线双缓冲替换（见 4.3），不重建视频管线；下载复用现有 `s3_fetch_to_temp`。

### 3.4 任务详情扩展

`GET /api/v1/tasks/{id}` 增加：

```json
"last_switch": {
  "state": "applied | failed | queued",
  "command": "audio | subtitle | logo",
  "message": "切换到音轨 1",
  "at": 1734750000
}
```

## 4. 线程内同步设计

### 4.1 命令结构（挂到任务与管线信息上）

```c
typedef enum {
    SWITCH_NONE = 0,
    SWITCH_AUDIO,
    SWITCH_SUBTITLE,
    SWITCH_LOGO
} SwitchCmdType;

typedef struct TaskSwitchCommand {
    /* 入参（服务端线程写，管线线程读） */
    SwitchCmdType type;
    int   audio_index;          /* -1 = off */
    int   subtitle_index;       /* -1 = off */
    char *subtitle_path;        /* 归属本结构，销毁时释放 */
    char *subtitle_charenc;
    char *logo_path;
    int   logo_visible;

    /* 同步与状态 */
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    volatile uint32_t version;  /* 命令版本号，工作线程对比是否已消费 */
    int    state;               /* QUEUED / APPLIED / FAILED */
    int    result;              /* 0 成功，负值为 AVERROR */
    char   result_err[256];
} TaskSwitchCommand;
```

挂接位置：

- `push_task`（服务端任务表）：持有 `TaskSwitchCommand *switch_cmd`，`g_lock` 保护入队。
- `TaskHandleProcessInfo->control->switch_cmd`：管线线程通过 `task_handle_process_info` 拿到同一指针。

### 4.2 命令生命周期与并发规则

1. **入队**：HTTP 处理线程在 `g_lock` 内校验参数（索引范围、外挂/内嵌互斥、URL 前缀），
   写入 `switch_cmd`，`version++`，`cond_signal`；同一任务命令串行化，后写覆盖未消费的旧命令。
2. **消费**：管线线程在安全边界加锁读命令，快照参数（字符串临时拷贝），置 `state=QUEUED→APPLYING`。
3. **生效**：按 4.4 的边界完成切换，写 `result / result_err`，`state=APPLIED/FAILED`，`cond_broadcast`。
4. **销毁**：任务退出时在主线程 `av_free` 命令内字符串并销毁锁/条件变量；旧临时字幕文件沿用现有 `unlink` 逻辑。

### 4.3 Logo 双缓冲（一期在线替换，不重建管线）

- `filter_graph_des->logo_frame` 改为双缓冲：`AVFrame *logo_a, *logo_b` + `logo_mutex`，
  当前帧指针由 `logo_current` 指向。
- 切换点：视频工作线程每帧在 overlay 取帧前读 `logo_current`（只读指针拷贝，不持锁叠加）。
- 换帧：新图经 `get_frame_from_jpeg_or_png_file2` 解码 → 未用缓冲分配/拷贝；`logo_mutex` 下
  交换 `logo_current`；旧帧延迟到下一帧叠加完成后 `av_frame_free`（引用计数归零时释放）。
- 隐藏：`visible=false` 时 overlay 旁路 logo 输入（logo buffersrc 送 NULL / 跳过 overlay 第二输入），
  不删除已解码帧。

### 4.4 音轨 / 字幕切换的安全边界（路线 B 重建时序）

```
主读包循环
  │
  ├─ av_read_frame 之后、分发之前：检查 switch_cmd 是否有待应用命令
  │     ├─ 置 switch_pending，停止读新包
  │     ├─ 等待 video_pkt_queue / audio_pkt_queue 排空（水位 0，出队计数对齐）
  │     ├─ join 已启动的音/视频工作线程（复用现有 EOF join 路径）
  │     ├─ 关闭当前解码器 / 滤镜图 / 音频重采样 / 输出封装
  │     │
  │     ├─ 按新参数重建：
  │     │    ├─ 音频：重选 input stream → 解码器 → 重采样 → 输出音频流参数
  │     │    ├─ 字幕：销毁旧 AssContext → 新索引/新路径重建（init_ass / init_subtitles /
  │     │    │         init_subtitles_dynamic）→ 重建字幕 buffersrc
  │     │    └─ 视频管线保持不动（CUDA 上下文 hw_device_ctx 复用，不重复初始化）
  │     │
  │     ├─ 重开 RTSP 输出封装并恢复主循环
  │     └─ 回写命令结果（APPLIED/FAILED + result_err）
```

具体同步点对照现有代码：

| 同步点 | 位置 | 动作 |
|---|---|---|
| 命令检查点 | 主循环 `av_read_frame` 之后、`stream_mapping` 分发之前（`push_stream_thread.c:1085` 附近） | 取命令、置 `switch_pending`，阻止新包入队 |
| 音频排空边界 | 音频工作线程从 `audio_pkt_queue` 取包循环；队列水位 0 且最后一帧已写完封装 | 保证无在飞音频帧后再换解码器/重采样 |
| 字幕重建边界 | 视频工作线程 overlay 叠加前、字幕 buffersrc `av_buffersrc_add_frame` 之前（`push_stream_thread.c:2097` 附近） | 只换字幕上下文与字幕源，不碰视频解码器 |
| 封装重置边界 | 重建输出流处（`push_stream_thread.c:703-795` 音频编码参数初始化段） | 音轨编码/声道/采样率变化时重建输出音频流；FLV 头在重建时重写 |
| CUDA 复用 | `hw_device_ctx` 在 `add_input_stream_cuda` 之前已创建 | 重建只重建解码器/滤镜，不重复初始化 CUDA 设备 |

### 4.5 失败处理与回滚

- 命令校验失败（400）：不入队，旧轨继续推流。
- 重建失败（解码打不开、字幕解析失败、封装重连失败）：命令 `state=FAILED`，保留失败前可用状态；
  若视频管线也已不可恢复，按现有 `goto end` 路径结束任务并写 `error`。
- 切换期间 `GET /tasks/{id}` 的 `position_ms` 暂停推进，`last_switch.state=switching`。

## 5. 边界与风险

- **直播源**：不可 seek，重建后从当前播放位置/最近关键帧重新起流，不保证无缝。
- **多音轨编码差异**：AAC/AC3/MP3 混存时，重采样与编码参数必须按新轨重建；输出音频编码固定为当前封装配置。
- **字幕格式**：`.ass` 走 `init_ass`（含 UTF-16 BOM 嗅探 + iconv）；`.srt` / 内嵌文本走 `init_subtitles`；
  PGS/位图字幕换轨走现有 `handle_pgs_sub` 分支。
- **编码固定 UTF-8**：一期 `subtitle_charenc` 仍由命令显式传入；GBK 字幕需调用方指定编码。
- **并发**：同一任务命令串行；Logo 双缓冲锁粒度只保护帧指针交换，不持锁做叠加解码。
- **资源归属**：切换释放的旧解码器/滤镜/帧必须走现有 `avcodec_free_context` / `av_filter_graph_free` /
  `av_frame_free` 路径，避免重建泄漏；旧临时字幕文件在新轨生效后 `unlink`。

## 6. 改动文件清单（预估）

| 文件 | 改动 |
|---|---|
| `push_stream_server.c` | `push_task` 加 `switch_cmd`；三个新路由（tracks 查询/切换、logo 切换）；参数校验与入队；`last_switch` 详情回读；轨道探测信息回填 |
| `complex_filter.h` | `TaskSwitchCommand` 结构；`TaskHandleProcessControl` 挂 `switch_cmd`；logo 双缓冲字段 |
| `push_stream_thread.c` | 命令消费循环；排空/join 边界；`rebuild_pipeline_for_switch()`；字幕重建调用；logo 双缓冲交换 |
| `push_stream_cuda_thread.c` / `push_stream.c` | 同步 CUDA 分支与普通分支的切换点与重建路径 |
| `complex_filter.c` | `AssContext` 销毁/重建辅助；logo 帧解码与双缓冲辅助；字幕 buffersrc 重建 |
| `README.md` | 接口表补 3.1–3.3 端点与请求示例 |

## 7. 一期验收测试矩阵

1. 4K HEVC + CUDA + `.ass`：在线换外挂字幕（`.ass` → `.srt`）、关闭字幕、恢复默认字幕。
2. 1080p CPU(x264) + 多音轨 MKV：切换音轨（AAC → AC3）、关闭音频、恢复音频。
3. Logo：换图、隐藏、恢复默认；叠加位置/尺寸跟随新帧。
4. 异常：越界 `audio_index`、不可达字幕 URL、损坏 SRT；确认旧轨不崩、`last_switch` 报失败。
5. 稳定性：切换后连续推流 10 分钟，容器 `restarts=0`，无 `Changing video frame properties` 告警。

---

## 8. 一期实际落地说明（与上文初始设计差异）

最终实现选择「任务级隔离」而非在主推流线程内加切换点，保证普通任务路径零改动：

- 新任务字段 `hot_switch:true` 才启用；`handle_create` 为该任务创建 `HotSwitchTask`（`avlaoflch/hot_switch.c/.h`），
  由独立监督线程管理代管线；普通任务仍走原 `TaskHandleProcessInfo` + `push2rtsp_sub_logo_thread` 路径。
- 切换采用「软重建」：监督线程校验/下载新资源 → 取消并 join 旧代 → 回收信息结构/临时文件 → 以新参数启动新一代；
  每条代仍复用既有 `push2rtsp_sub_logo_thread`，因此自带 `hot_switch` 的失败隔离，不影响其它任务。
- `push_stream_thread.c` 仅增加两个受控改动（仅 `control->resume_seek_ms > 0` 时生效）：
  1. 打开输入并 `find_stream_info` 后，探测前后最近关键帧并 seek 续播；
     新代控速基准改为与首包 pts 对齐，避免 `rate_emu` 按绝对时间戳干等或快进。
  2. RTSP muxer 带 `AVFMT_NOFILE` 标志，原清理逻辑因此跳过 `av_write_trailer`，导致旧代
     发布 TCP 会话不释放、lal 侧 `stream already exist` 使切换后重连失败；现改为写过头即调用
     `av_write_trailer` 发送 TEARDOWN。
- Logo 切换一期未做在线双缓冲，`PUT /api/v1/tasks/{id}/logo` 与音轨/字幕一样走代重建；
  隐藏 Logo 时 overlay 使用 2x2 透明 PNG（`k_hidden_logo_png`）。
- 纯音轨切换优化（消除约 1 秒发布空窗）：控制块 `TaskHandleProcessControl` 新增
  `audio_switch_req/audio_switch_index/audio_switch_done/audio_switch_ret`。监督线程判定为纯音轨变化
  （`audio_index` 变化且新旧均 `>=0`，字幕/Logo 与临时文件未变）时，先请求当前代主循环原地切换：
  `hs_try_inplace_audio_switch()` 先让音频队列 `AVERROR_EOF` 排空并 join 旧音频线程，校验目标音频流与输出
  编码器采样率/声道一致后，释放旧音频滤镜图与旧解码器，在原音频槽重建目标音轨解码器并重启音频工作线程，
  同时更新 `stream_mapping`；主循环与 RTSP 输出会话保持存活。成功记为 `applied(in-place)`；失败/超时或不兼容
  （关闭/开启音频、参数不一致）则清理请求并回退原整代软重建（`applied:`）。
- 控速重对齐：`rate_emu` 主循环发现某输入流相对墙钟偏离超过 5 秒时（如远端 HTTP 读取停顿 14 秒后恢复），
  重设该流 `ist->start` 锚点后再按 pts 节流，避免把十几秒内容瞬间灌给编码器/RTSP（客户端快进/卡顿）。
- 音频原地切换实测：使用正常交错双音轨素材（AAC 48k stereo，`hs_ok.mkv`）在 CPU x264 与 CUDA 路径分别切换
  1→2→1，任务保持 running、lal 侧 `new rtsp PubSession` 计数保持 1、音频输出 pts 连续无缺口、
  `last_switch` 为 `applied(in-place)`；切 `audio_index=-1` 正确回退整代重建（lal 发布会话数 +1），无崩溃。
- 端点：`GET/POST /api/v1/tasks/{id}/tracks`、`PUT|POST /api/v1/tasks/{id}/logo`；
  任务详情扩展 `hot_switch/switching/audio_index/subtitle/subtitle_index/subtitle_charenc/logo/logo_visible/tracks_probe/last_switch`。
- 已实测（CPU x264 与 CUDA hevc_nvenc）：多音轨切换、外挂 ASS/SRT 切换、内嵌字幕切换/关闭、
  内嵌 PGS 位图字幕（`hdmv_pgs_subtitle`）切换与 CUDA overlay 渲染、Logo 替换/隐藏、取消、非法索引拒绝（旧代继续）、
  普通非热切换任务回归、切换后 RTSP 重连。
- PGS 字幕崩溃修复：`SubtitleFrame` 原先用 `av_malloc` 未初始化，`q_count/q_frame` 为随机值，第一条 PGS 字幕入队时
  越界写/释放野指针导致服务端 SIGSEGV 并清空任务表。现改为 `av_mallocz` 并初始化互斥锁；字幕队列入队/清屏/挑选/淘汰
  全程加锁，视频线程通过 `display_frame` 独立引用避免淘汰旧 cue 时 UAF；解码后的 `AVSubtitle` 统一 `avsubtitle_free`。
- 已知限制：整代重建续播按关键帧对齐（误差 ≤ 半个 GOP）；不可 seek 的输入（HTTP 无 Range、直播流）会退化为重新定位起流。
  纯音轨原地切换要求目标音轨的采样率/声道与当前输出音频编码参数一致，且输入流正常交错；否则自动回退整代重建。

### 字幕原地切换（切 PGS 后播放端 HEVC 报错修复）

- 现象：运行中从文本字幕切到内嵌 PGS 后，已连接的 mpv 持续报 `hevc: Could not find ref with POC 0`、`Duplicate POC in a sequence: 0`、`Skipping invalid undecodable NALU: 19`。
- 根因：字幕切换原先走整代软重建，RTSP 发布连接 TEARDOWN 后重新 ANNOUNCE；lalserver 不会关闭已有订阅者，旧 mpv 连接被直接灌入新发布者的 RTP（序列号/时间戳/编码器 POC 均重置），解码器进入不可恢复状态。
- 修复：新增纯字幕原地切换（`TaskHandleProcessControl.sub_switch_*` + `hs_try_inplace_subtitle_switch`），仅替换字幕输入解码器、映射表与 `FilterGraph.ass/sub_frame`，视频滤镜/编码器、输出封装及 RTSP 发布会话全部保持不变；`FilterGraph` 增加 `sub_lock` 同步主循环字幕包解码、视频线程字幕渲染/提交与切换替换。支持内嵌文本、内嵌 PGS（位图队列）、外挂 ASS/SRT、关闭字幕；初始未选字幕的任务预留一个空输入流槽位，避免主循环中扩容数组导致视频线程缓存指针失效。切换前将 `filter_graph_des->subtitle_frame` 从旧 PGS 的 `display_frame` 脱钩回空白帧，防止旧上下文释放后视频线程 double free。
- 验证：`pgs_text_test.mkv`（subrip index 2 + PGS index 3）CUDA 1080p 热切换 `2→3→2`，`applied(in-place)`，lalserver 仅一个 `PubSession`，mpv 跨切换无 HEVC/POC/cseq/PTS 报错；抓帧确认切前文本字幕、切后 PGS 字幕（`(PANTS)`）均正确渲染；任务正常结束无崩溃。

### Logo 原地切换

- 纯 Logo 切换（换图或 `visible:false/true`）新增 `TaskHandleProcessControl.logo_switch_*`：监督线程下发目标 Logo 路径，主循环调用 `get_frame_from_jpeg_or_png_file2` 加载新帧并原子交换 `FilterGraph.logo_frame`（旧模板帧放入 `logo_retired`，线程结束时统一释放），再置 `FilterGraph.logo_rebuild_req`。
- 视频线程在下一帧进入滤镜前发现该标志，释放旧滤镜图并将 `*filter_graph` 置空后重建（适配 Logo 尺寸变化），视频解码器、编码器和 RTSP 输出会话不变；`logo_visible=false` 继续使用 2x2 全透明 PNG 路径。
- 验证：CUDA 1080p 任务初始 300x100 红色 Logo，运行中原地切 500x200 蓝色 Logo → 隐藏 → 恢复显示：3 次均 `applied(in-place)`，lalserver 仅 1 个 `PubSession`，mpv 无 HEVC/POC/cseq/PTS 报错，抓帧确认 Logo 尺寸/颜色/隐藏状态均正确，任务正常结束无崩溃。
