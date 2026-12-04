/*
 * PushStreamCudaThread 示例入口。
 *
 * 用法:
 *   PushStreamCudaThread input subtitle rtsp video_index audio_index subtitle_index [logo.png]
 *
 * 说明:
 *   - subtitle 为空字符串时表示不加载外挂字幕；
 *   - logo.png 省略时使用默认 logo 路径；
 *   - 推流管线内部会接管并释放 logo_frame，示例只负责释放任务信息。
 */
#include <libavformat/avformat.h>
#include <libavutil/log.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "complex_filter.h"
#include "push_stream_cuda_thread.h"
#include "version.h"

#define DEFAULT_LOGO_PATH "/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png"

static void print_usage(int level, const char *prog)
{
    av_log(NULL, level,
            "usage: %s input subtitle rtsp video_index audio_index subtitle_index [logo.png]\n"
            "\n"
            "PushStreamCudaThread V%s\n"
            "使用 CUDA 硬件加速（hevc_cuvid/h264_cuvid 硬解 + hevc_nvenc/h264_nvenc 硬编）推流。\n"
            "\n"
            "参数说明:\n"
            "  input           输入媒体来源：本地文件路径（.mkv/.mp4），或 http(s)/rtsp/rtmp/udp 等流式地址\n"
            "  subtitle        外挂字幕文件路径（.ass/.srt），传 \"\" 表示不加载外挂字幕\n"
            "  rtsp            RTSP 推流地址，如 rtsp://127.0.0.1:5544/live/test\n"
            "  video_index     视频流索引（ffprobe 输出的 index）\n"
            "  audio_index     音频流索引\n"
            "  subtitle_index  内嵌字幕流索引，-1 表示不读取内嵌字幕\n"
            "  logo.png        Logo 图片路径（可选，默认 %s）\n"
            "\n"
            "选项:\n"
            "  -h, --help      显示本帮助并退出\n",
            prog, AVLAOFLCH_VERSION, DEFAULT_LOGO_PATH);
}

int main(int argc, char **argv)
{
    const char *logo_path;
    TaskHandleProcessInfo *info;
    AVFrame *logo_frame;
    AVRational logo_tb = {0};
    AVRational logo_fr = {0};
    int ret;

    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        print_usage(AV_LOG_INFO, argv[0]);
        return 0;
    }
    if (argc < 7) {
        print_usage(AV_LOG_ERROR, argv[0]);
        return 1;
    }
    logo_path = (argc > 7) ? argv[7] : DEFAULT_LOGO_PATH;

    av_log_set_level(AV_LOG_INFO);

    info = task_handle_process_info_alloc();
    if (!info) {
        av_log(NULL, AV_LOG_ERROR, "Could not allocate task handle process info\n");
        return 1;
    }
    info->video_codec_id = AV_CODEC_ID_HEVC;
    info->control->subtitle_time_offset = 0;
    info->control->subtitle_charenc = "UTF-8";
    info->encodec_para->v_gop_size = 120;
    info->encodec_para->v_max_b_frames = 5;
    info->encodec_para->aq_min = 60;
    info->encodec_para->aq_max = 60;

    logo_frame = get_frame_from_jpeg_or_png_file2(logo_path, &logo_tb, &logo_fr);
    if (!logo_frame) {
        av_log(NULL, AV_LOG_ERROR, "Could not load logo file: %s\n", logo_path);
        task_handle_process_info_free(info);
        return 1;
    }

    ret = push2rtsp_sub_logo_cuda_thread(argv[1],
                                         atoi(argv[4]),
                                         atoi(argv[5]),
                                         atoi(argv[6]),
                                         argv[2],
                                         &logo_frame,
                                         argv[3],
                                         true,
                                         true,
                                         480,
                                         480 * 6,
                                         480 * 3,
                                         info);

    /* 管线成功接管后会把它置为 NULL，这里做兜底释放 */
    if (logo_frame)
        av_frame_free(&logo_frame);
    task_handle_process_info_free(info);

    return ret == 0 ? 0 : 1;
}
