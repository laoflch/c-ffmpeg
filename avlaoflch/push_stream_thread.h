
/*
*/

#ifndef PUSH_STREAM_LAOFLCH_THREAD_H
#define PUSH_STREAM_LAOFLCH_THREAD_H

#include <stdbool.h>
#include <stdint.h>
#include <libavutil/frame.h>
#include "complex_filter.h"

/*  push2rtsp_sub_logo_thread
 * 将视频流通过rtsp协议推送到直播服务器，硬编字幕,并实现logo 的周期淡入淡出
 * 
 *
 * video_file_path:
 * video_index:
 * audio_index:
 * subtitle_file_path:
 * logo_frame:
 * rtsp_pusth_path:
 * if_logo_fade:
 * duration_frames:
 * interval_frames:
 * present_frames:
 * task_handle_process_info:
 *
 **/

int push2rtsp_sub_logo_thread(const char *video_file_path, const int video_index, const int audio_index,const int subtitle_index,const char *subtitle_file_path,AVFrame **logo_frame,const char *rtsp_push_path,bool if_hw,bool if_logo_fade,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames,TaskHandleProcessInfo *task_handle_process_info);



#endif /*PUSH_STREAM_CUDA_LAOFLCH_THREAD_H*/
