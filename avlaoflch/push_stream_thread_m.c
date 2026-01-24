/*
*/
#include <libavutil/timestamp.h>
#include <libavutil/fifo.h>
#include <libavutil/opt.h>
#include "imgutils.h"
#include <libavutil/bprint.h>
#include <libavutil/time.h>//必须引入，否则返回值int64_t无效，默认返回int,则会出现负值情况
#include <libavutil/audio_fifo.h>
#include <libavutil/hwcontext.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
//#include <libavfilter/drawutils.h>
#include <unistd.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/parseutils.h>
#include <libavutil/imgutils.h>
#include "thread.h"
#include <libavutil/threadmessage.h>
#include <libswscale/swscale.h>


#include "complex_filter.h"
#include "push_stream.h"
#include "push_stream_cuda_thread.h"
#include "subtitle.h"
#include "ass/ass.h"
#include <ass/ass_types.h>





  int main(int argc, char **argv)
  {


    /* while(1){
       int64_t current_timestap=av_gettime_relative_customer();
       printf("now:%"PRId64"\n",current_timestap);

       }*/







    av_log_set_level(AV_LOG_DEBUG);
    if (argc < 4) {
      printf("usage: %s input output\n"
          "API example program to remux a media file with libavformat and libavcodec.\n"
          "The output format is guessed according to the file extension.\n"
          "\n", argv[0]);
      return 1;
    }
    const char *in_filename, *subtitle_filename, *rtsp_path;
    AVFilterContext **logo_ctx;
    int ret;
    bool if_hw=false;
    in_filename  = argv[1];
    subtitle_filename =argv[2];
    rtsp_path = argv[3];
    //printf("##################");
    //
    AVRational logo_tb = {0};
    AVRational logo_fr = {0};
    AVFrame *logo_frame = get_frame_from_jpeg_or_png_file2("/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png",&logo_tb,&logo_fr);
    //AVFrame *logo_frame = get_frame_from_jpeg_or_png_file2("/home/laoflch/Documents/laoflch-mc-log22.png",&logo_tb,&logo_fr);

    TaskHandleProcessInfo *info=task_handle_process_info_alloc();
    info->video_codec_id=AV_CODEC_ID_H264;
    //info->height=1080;
    //info->width=1920;
    //info->bit_rate= 10000000;
    //info->bit_rate= -1;
    //
    //info->audio_channels=6;
    //info->control=av_mallocz(sizeof(TaskHandleProcessControl));
    //info->control->subtitle_time_offset=-10000;
    info->control->subtitle_charenc="UTF-8";
    printf("##################1 %s \n",subtitle_filename);
    //info->control->seek_time=1415;


    //info->control->seek_time=1000;
    info->encodec_para->v_gop_size=120;
    info->encodec_para->v_max_b_frames=5;

    //info->encodec_para->aq_min=0;
    //info->encodec_para->aq_max=0;

 av_log(NULL,AV_LOG_DEBUG,"main set enc_ctx vq_min:%d vq_max:%d\n",info->encodec_para->vq_min,info->encodec_para->vq_max);

    //ret=push_video_to_rtsp_subtitle_logo(in_filename,atoi(argv[4]),atoi(argv[5]), subtitle_filename, &logo_frame,rtsp_path,if_hw,true,480,480*6,480*3,info);
    ret=push2rtsp_sub_logo_thread(in_filename,atoi(argv[4]),atoi(argv[5]), atoi(argv[6]),subtitle_filename, &logo_frame,rtsp_path,if_hw,true,480,480*6,480*3,info);

    //printf("in_filename:%s \n",in_filename);
    //task_handle_process_info_free(info) ;  
    return 0;
  }

