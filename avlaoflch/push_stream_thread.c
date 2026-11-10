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
#include "push_stream_thread.h"
#include "push_stream_cuda_thread.h"
#include "subtitle.h"
#include "ass/ass.h"
#include <ass/ass_types.h>


/*  push2trtsp_sub_logo_thread
 * 将视频流通过rtsp协议推送到直播服务器，硬编字幕,并实现logo 的周期淡入淡出
 * 
 *
 * video_file_path:
 * video_index:
 * audio_index:
 * subtitle_index;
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

int push2rtsp_sub_logo_thread(const char *video_file_path, const int video_index, const int audio_index,const int subtitle_index,const char *subtitle_file_path,AVFrame **logo_frame,const char *rtsp_push_path,bool if_hw,bool if_logo_fade,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames,TaskHandleProcessInfo *task_handle_process_info)
{
    /* 与 CUDA 版本共用同一套分线程管线；if_hw=false 时走 CPU 编解码 */
    return push2rtsp_sub_logo_cuda_thread(video_file_path, video_index, audio_index, subtitle_index,
                                          subtitle_file_path, logo_frame, rtsp_push_path, if_hw,
                                          if_logo_fade, duration_frames, interval_frames,
                                          present_frames, task_handle_process_info);
}


 int all_subtitle_logo_native_video_codec_thread_func(HandleVideoThreadArg *arg ){
      int ret=0;
      int64_t s_frame_pts;//,s_pkt_duration;

      AVThreadMessageQueue **video_pkt_queue=NULL;



      if(arg->video_pkt_queue){
        video_pkt_queue=arg->video_pkt_queue;

      }else{
        av_log(NULL,AV_LOG_ERROR,"video queue is NULL!\n");

        return;
      }

      //AVPacket **pkt_point=av_mallocz(sizeof(AVPacket **));
      AVPacket *pkt;

      AVPacket *out_pkt=av_packet_alloc();
      ;

      AVFrame *frame=av_frame_alloc();

      //av_thread_message_flush(*video_pkt_queue);

      while(1){
        //printf("#################################---3 %d  %d\n",*video_pkt_queue,pkt);

        ret=av_thread_message_queue_recv(*video_pkt_queue, &pkt, 0);
        //printf("#################################---4 %d\n");

        if(ret<0){

          av_log(NULL,AV_LOG_ERROR,"video queue receive pkt failed!\n");
          //continue;
          if(ret==AVERROR_EOF){
            av_log(NULL,AV_LOG_ERROR,"video AVERROR_EOF !\n");

            return AVERROR_EOF;
          }
          continue;

        }else{

          //printf("#################################33 %"PRId64" %d\n",pkt->dts,ret);

          av_log(NULL,AV_LOG_DEBUG,"video pkt receive from queue :%"PRId64" %d \n",pkt->dts,pkt);

        }




        if(pkt!=NULL){

          //AVPacket *pkt=arg->pkt;
          //AVPacket *out_pkt=arg->out_pkt;
          //AVFrame *frame=arg->frame;
          AVCodecContext *dec_ctx=arg->dec_ctx;
          AVCodecContext **enc_ctx=arg->enc_ctx;
          AVFormatContext *fmt_ctx=arg->fmt_ctx;
          AVFormatContext *ofmt_ctx=arg->ofmt_ctx;
          int out_stream_index=arg->out_stream_index;
          int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,InputStream **,int *,OutputStream **)=arg->handle_interleaved_write_frame;
          InputStream **input_streams=arg->input_streams;
          int *stream_mapping=arg->stream_mapping;
          AVFilterGraph **filter_graph=arg->filter_graph;
          AVFilterContext **mainsrc_ctx=arg->mainsrc_ctx;
          AVFilterContext **logo_ctx=arg->logo_ctx;
          AVFilterContext **subtitle_ctx=arg->subtitle_ctx;
          AVFilterContext **resultsink_ctx=arg->resultsink_ctx;
          FilterGraph *filter_graph_des=arg->filter_graph_des;
          OutputStream **output_streams=arg->output_streams;



          //printf("#################################34 %"PRId64"\n",pkt->dts);
          //printf("#################################34-v1 %d  \n",dec_ctx);

          //printf("#################################34-v2 %d %d \n",pkt,ret);

          ret = avcodec_send_packet(dec_ctx, pkt);

          int64_t count=0;
          if (ret < 0) {
            av_log(NULL, AV_LOG_ERROR, "Error sending a packet for decoding %d \n",ret);
            return 1;
          } 

          while (ret >= 0) {
            ret = avcodec_receive_frame(dec_ctx, frame);
            //printf("dec_frame_video:pkt_pts:%"PRId64" pkt_dts:%"PRId64" duration:%d base_time:{%d %d} frame_pts:%"PRId64"  pic_type:%f frame_rate:%d \n",pkt->pts,pkt->dts,pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den,frame->pts,av_q2d(dec_ctx->framerate));
            if (ret == AVERROR(EAGAIN)) {

              av_frame_unref(frame);
              av_packet_unref(pkt);
              //printf("1 \n");
              // return ret;
              //
              continue;

            }else if( ret == AVERROR_EOF){
              //printf("2 \n");
              break;
            }else if (ret < 0) {
              av_log(NULL, AV_LOG_ERROR, "Error during decoding %d \n", ret);
              av_frame_unref(frame);
              //printf("3 \n");
              break ;
            }

            av_log(NULL, AV_LOG_DEBUG,"dec_frame1-2:pts:%"PRId64" dts:%"PRId64" duration:%d base_time:{%d %d} \n",frame->pts,pkt->pts,pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den);

            s_frame_pts=frame->pts;
//frame->pict_type=AV_PICTURE_TYPE_;

            //printf("frame_pict_type:%d \n", pkt->flags);

            //处理视频滤镜 
            //这两个变量在本文里没有用的，只是要传进去。
            AVFilterInOut *inputs, *cur, *outputs;

            inputs=av_mallocz(sizeof(*inputs));
            outputs=av_mallocz(sizeof(*outputs));

            AVRational logo_tb = {0};
            AVRational logo_fr = {0};

            AVFrame *logo_frame;//,*subtitle_empty_frame; 
            AVBufferSrcParameters *main_buffersrc_par,*subtitle_buffersrc_par;
            logo_frame=*(filter_graph_des->logo_frame);
            if(  *filter_graph==NULL ){
              AVFilterGraph *filter_graph_point;

              AVFilterContext *mainsrc_ctx_point,*subtitle_ctx_point,*logo_ctx_point,*resultsink_ctx_point ;
              //初始化滤镜容器
              filter_graph_point = avfilter_graph_alloc();

              *filter_graph=filter_graph_point;
              if (!filter_graph) {
                av_log(NULL, AV_LOG_ERROR,"Error: allocate filter graph failed\n");
                return -1;
              }

              //filter_graph_point->nb_threads=20;
              //filter_graph_point->thread_type=FF_THREAD_FRAME;
              ;
              AVRational tb = dec_ctx->time_base;
              AVRational fr = dec_ctx->framerate;
              AVRational sar = frame->sample_aspect_ratio;

              AVBPrint args;
              av_bprint_init(&args, 0, AV_BPRINT_SIZE_AUTOMATIC);

              av_bprintf(&args,
                  "buffer=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[main];"
                  "buffer=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[logo];"

                  "buffer=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[subtitle];"

                  "[main][logo]overlay=x=W-w:y=H-h-%d[main_logo];"
                  "[main_logo][subtitle]overlay=x=(W-w)/2:y=H-h-%d[result];"

                  //"[main]format=yuv420p[result_2];" 
                  //"[result]scale_cuda=format=yuv420p[result_2];"
                  "[result]buffersink",
                  dec_ctx->width, dec_ctx->height,frame->format, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,//  (*enc_ctx)->width,(*enc_ctx)->height,
                  logo_frame->width,logo_frame->height,AV_PIX_FMT_RGBA,tb.num,tb.den,sar.num, sar.den,fr.num,fr.den,
                  (*enc_ctx)->width, (*enc_ctx)->height,AV_PIX_FMT_YUVA420P, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,ENCODE_ALIGN_BITS,ENCODE_ALIGN_BITS
                  //frame->width-logo_frame->width,frame->height-logo_frame->height
                  //,1920,808
                  );


              ret = avfilter_graph_parse2(filter_graph_point, args.str, &inputs, &outputs);
              //printf("@@@@@@@@@@@@@@@@@@@@@@@235\n" );
              if (ret < 0) {
                av_log(NULL, AV_LOG_ERROR,"Cannot parse2 graph\n");
                return ret;
              }
              //printf("##########################1213########################\n");
              main_buffersrc_par=av_buffersrc_parameters_alloc();
              memset(main_buffersrc_par,0,sizeof(*main_buffersrc_par));

              //main_buffersrc_par->format=AV_PIX_FMT_UDA;
              //main_buffersrc_par->hw_frames_ctx=av_buffer_ref(frame->hw_frames_ctx);


              //filter_graph_des->main_src_hw_frames_ctx=&main_buffersrc_par->hw_frames_ctx;

              //根据 名字 找到 AVFilterContext
              mainsrc_ctx_point = avfilter_graph_get_filter(filter_graph_point, "Parsed_buffer_0");



              av_buffersrc_parameters_set(mainsrc_ctx_point,main_buffersrc_par);

              *mainsrc_ctx=mainsrc_ctx_point;





              logo_ctx_point = avfilter_graph_get_filter(filter_graph_point, "Parsed_buffer_1");
              *logo_ctx=logo_ctx_point;
              subtitle_ctx_point = avfilter_graph_get_filter(filter_graph_point, "Parsed_buffer_2");
              *subtitle_ctx=subtitle_ctx_point;
              resultsink_ctx_point = avfilter_graph_get_filter(filter_graph_point, "Parsed_buffersink_5");

              *resultsink_ctx=resultsink_ctx_point;

              //正式打开滤镜
              ret = avfilter_graph_config(filter_graph_point, fmt_ctx);

              if (ret < 0) {
                av_log(NULL, AV_LOG_ERROR,"Cannot configure graph\n");
                return ret;
              }


              avfilter_inout_free(&inputs);
              avfilter_inout_free(&outputs);



              /*处理外挂ass,srt 字幕
               *
               * 初始化AssContext*/

              if ((filter_graph_des->subtitle_path!=NULL&&strcmp(filter_graph_des->subtitle_path,"")>0&&filter_graph_des->ass==NULL)||(filter_graph_des->subtitle_stream_index>=0&&!(filter_graph_des->sub_frame)&&strcmp(filter_graph_des->subtitle_path,"")==0)){

                filter_graph_des->ass = (AssContext *)av_malloc(sizeof(AssContext));
                filter_graph_des->ass->filename=filter_graph_des->subtitle_path;
                filter_graph_des->ass->stream_index=-1;
                filter_graph_des->ass->charenc=filter_graph_des->subtitle_charenc;

                // printf("###################charenc %s \n",filter_graph_des->ass->charenc);
                filter_graph_des->ass->force_style=NULL;
                filter_graph_des->ass->fontsdir=NULL;
                filter_graph_des->ass->original_w=0;
                filter_graph_des->ass->alpha=0;
                filter_graph_des->ass->renderer=NULL;


                int ret = init(filter_graph_des->ass);

                if (ret < 0)
                  return ret;

                config_input(filter_graph_des->ass, AV_PIX_FMT_RGBA,  (*enc_ctx)->width,(*enc_ctx)->height);

                //config_input(filter_graph_des->ass, AV_PIX_FMT_RGBA,  3840,2160);
                if(filter_graph_des->subtitle_stream_index>=0&&!(filter_graph_des->sub_frame)){
                  //动态加载字幕文件
                  init_subtitles_dynamic(filter_graph_des->ass,filter_graph_des->subtitle_dec_ctx);

                }else if(endWith(filter_graph_des->ass->filename,LAOFMC_SUB_FILE_ASS_SUFFIX)){
                  //printf("@@@@@@@@@@@@@@@@@@@@@@@2345 %s %s \n",filter_graph_des->ass->filename,LAOFMC_SUB_FILE_ASS_SUFFIX);
                  init_ass(filter_graph_des->ass);


                }else{
                  //printf("@@@@@@@@@@@@@@@@@@@@@@@234 %d %d \n",12,23);

                  init_subtitles(filter_graph_des->ass);

                }




              }
            }



            /*完成滤镜初始化*/

            /*打开enc_ctx*/

            if(!output_streams[0]->initialized){

              output_streams[0]->initialized=1;

            }

            if(1){

              if(1){//switch logo overlaoy
                /**
                 * 根据overlay的叠加顺序，必须上层先追加frame，再追加下层,如:logo_ctx必须先add，之后才能add mainsrc_ctx
                 * 如果帧要重复使用，则add的必须选用AV_BUFFERSRC_FLAG_KEEP_REF这个选项，确保frame被复制之后再add，且add之后不清空frame数据
                 * 如果图片要转换成视频流，则必须设置frame的pts
                 *
                 *
                 */                   

                AVFrame *new_logo_frame;
                new_logo_frame=av_frame_alloc();



                new_logo_frame->width=logo_frame->width;
                new_logo_frame->height=logo_frame->height;
                new_logo_frame->format=logo_frame->format;

                ret=av_frame_get_buffer(new_logo_frame, 0);
                if (ret<0){
                  av_log(NULL, AV_LOG_ERROR,"Error: fill new logo frame failed:%d \n",ret);

                }
                ret=av_frame_copy_props(new_logo_frame, logo_frame);
                ret=av_frame_copy(new_logo_frame, logo_frame);
                if (ret<0){
                  av_log(NULL, AV_LOG_ERROR,"Error: copy logo frame failed:%d \n",ret);

                }
                new_logo_frame->pts=s_frame_pts;//frame的pts为0,需要设置为frame的pts
                if (filter_graph_des->if_fade ){

                  handle_logo_fade(new_logo_frame,filter_graph_des->duration_frames,filter_graph_des->interval_frames,filter_graph_des->present_frames);


                }


                //处理text字幕
                //if (filter_graph_des->subtitle_path!=NULL&&strcmp(filter_graph_des->subtitle_path,"")>0&&filter_graph_des->ass!=NULL){
                if (filter_graph_des->ass!=NULL){
                  //printf("subtite frame pts:%s %s \n", av_ts2str(s_frame_pts),av_ts2str(av_rescale_q(filter_graph_des->subtitle_time_offset*1000,AV_TIME_BASE_Q,dec_ctx->time_base)));
                  bool if_empty_subtitle=*(filter_graph_des->subtitle_frame)==*(filter_graph_des->subtitle_empty_frame)?true:false;
                  if(filter_graph_des->subtitle_time_offset>0){ 
                    frame->pts=s_frame_pts+av_rescale_q(filter_graph_des->subtitle_time_offset*1000,AV_TIME_BASE_Q,dec_ctx->time_base);//-av_rescale_q(input_streams[stream_mapping[pkt->stream_index]]->seek_offset*AV_TIME_BASE,AV_TIME_BASE_Q,dec_ctx->time_base);
                  }else if (filter_graph_des->subtitle_time_offset<0){
                    frame->pts=s_frame_pts-av_rescale_q(-filter_graph_des->subtitle_time_offset*1000,AV_TIME_BASE_Q,dec_ctx->time_base);//-av_rescale_q(input_streams[stream_mapping[pkt->stream_index]]->seek_offset*AV_TIME_BASE,AV_TIME_BASE_Q,dec_ctx->time_base);

                  }else {
                    frame->pts=s_frame_pts;//-av_rescale_q(input_streams[stream_mapping[pkt->stream_index]]->seek_offset*AV_TIME_BASE,AV_TIME_BASE_Q,dec_ctx->time_base);

                  }

                  handle_subtitle2image(filter_graph_des->subtitle_frame,frame->pts,filter_graph_des->ass, av_mul_q(dec_ctx->time_base,(AVRational){dec_ctx->ticks_per_frame,1}),&if_empty_subtitle);
                  frame->pts=s_frame_pts;


                  //printf("set empty %d \n",*(filter_graph_des->subtitle_frame)) ;
                  if(if_empty_subtitle){

                    *(filter_graph_des->subtitle_frame)=*(filter_graph_des->subtitle_empty_frame);
                  }else{

                  }
                }else if(filter_graph_des->sub_frame){

                  bool if_empty_subtitle=*(filter_graph_des->subtitle_frame)==*(filter_graph_des->subtitle_empty_frame)?true:false;
                  handle_pgs_sub(filter_graph_des->subtitle_frame,filter_graph_des->sub_frame,s_frame_pts, dec_ctx->time_base,&if_empty_subtitle);

                  if(if_empty_subtitle){
                    //printf("iiiiiiiiiiiii3 %d %d \n",sub_frame->is_display,sub_frame->pts);
                    *(filter_graph_des->subtitle_frame)=*(filter_graph_des->subtitle_empty_frame);
                    //printf("iiiiiiiiiiiii3 %d %d \n",(*(filter_graph_des->subtitle_frame))->width,(*(filter_graph_des->subtitle_frame))->height);
                  }else{

                  }


                } 
                (*(filter_graph_des->subtitle_frame))->pts=s_frame_pts;
                subtitle_buffersrc_par=av_buffersrc_parameters_alloc();
                //memset(subtitle_buffersrc_par,0,sizeof(*subtitle_buffersrc_par));
                subtitle_buffersrc_par->width=(*(filter_graph_des->subtitle_frame))->width;
                subtitle_buffersrc_par->height=(*(filter_graph_des->subtitle_frame))->height;
                subtitle_buffersrc_par->format=AV_PIX_FMT_YUVA420P;

                av_buffersrc_parameters_set(*subtitle_ctx,subtitle_buffersrc_par);

                ret = av_buffersrc_add_frame_flags(*subtitle_ctx, (*(filter_graph_des->subtitle_frame)),AV_BUFFERSRC_FLAG_KEEP_REF);

                if(ret < 0){
                  av_log(NULL, AV_LOG_ERROR, "Error: av_buffersrc_add_frame failed\n");
                  av_frame_unref(frame);
                  logo_frame=NULL;
                  av_packet_unref(pkt);
                  av_packet_unref(out_pkt);

                }
                //printf("add subtile frame pts:%d %d \n", *(filter_graph_des->subtitle_frame),*(filter_graph_des->subtitle_empty_frame));
                //printf("ttttttttttttt %d \n",*logo_ctx);
                ret = av_buffersrc_add_frame(*logo_ctx, new_logo_frame);


                if(ret < 0){
                  av_log(NULL, AV_LOG_ERROR, "Error: av_buffersrc_add_frame failed\n");
                  av_frame_unref(frame);
                  av_frame_unref(new_logo_frame);
                  av_frame_free(&new_logo_frame);
                  logo_frame=NULL;
                  av_packet_unref(pkt);
                  av_packet_unref(out_pkt);
                }
                av_frame_unref(new_logo_frame);
                av_frame_free(&new_logo_frame);
              }
              //处理主流
              ret = av_buffersrc_add_frame_flags(*mainsrc_ctx, frame,AV_BUFFERSRC_FLAG_PUSH);

              if(ret < 0){
                av_frame_unref(frame);
                //av_frame_unref(sw_frame);
                av_packet_unref(pkt);
                av_packet_unref(out_pkt);
                av_log(NULL, AV_LOG_ERROR, "Error: av_buffersrc_add_frame failed\n");
                //return ret;
              }
              //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&3 \n");
              av_frame_unref(frame);
              av_log(NULL, AV_LOG_DEBUG,"a add %d %d \n",(*(filter_graph_des->subtitle_frame)),filter_graph_des->subtitle_frame);
              //free(subtitle_buffersrc_par);

              while(1){
                ret = av_buffersink_get_frame(*resultsink_ctx, frame);

                if( ret == AVERROR_EOF ){
                  //没有更多的 AVFrame
                  av_log(NULL, AV_LOG_DEBUG, "no more avframe output\n");
                  break;
                }else if( ret == AVERROR(EAGAIN) ){
                  //需要输入更多的 AVFrame
                  av_log(NULL, AV_LOG_DEBUG, "need more avframe input\n");
                  av_frame_unref(frame);
                  av_packet_unref(pkt);
                  av_packet_unref(out_pkt);
                  break;
                  //return ret;
                }

                av_log(NULL, AV_LOG_DEBUG,"a2 add %d %d \n",(*(filter_graph_des->subtitle_frame)),filter_graph_des->subtitle_frame);
                break; 
              }
              //break;
              }
              int ret_enc;

              //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&4 %d \n",ret_enc);
              /* 统一时间戳归一化：输出帧 PTS 从 0 开始 */
              timestamp_normalize_frame(frame, output_streams[out_stream_index], input_streams[stream_mapping[pkt->stream_index]]);
              ret_enc = avcodec_send_frame(*enc_ctx, frame);
              if (ret_enc < 0) {
                av_frame_unref(frame);
                av_log(NULL,AV_LOG_ERROR, "Error sending a frame for encoding %d \n",ret_enc);
                //continue;
              }
              while (1) {
                ret_enc = avcodec_receive_packet(*enc_ctx, out_pkt);

                if (ret_enc == AVERROR(EAGAIN)) {
                  //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&4 %d \n",ret_enc);
                  av_frame_unref(frame);
                  if (filter_graph_des->if_hw){
                    //            av_frame_free(&sw_frame);
                  } 
                  break;

                } else if( ret_enc == AVERROR_EOF){
                  //       av_frame_unref(sw_frame);
                  //      av_frame_free(&sw_frame);
                  break;
                } else if (ret_enc < 0) {
                  av_frame_unref(frame);
                  //     av_frame_free(&sw_frame);
                  av_log(NULL,AV_LOG_ERROR, "Error during encoding\n",NULL);
                  break; 
                }
                av_log(NULL,AV_LOG_DEBUG, "encodec packet pts:%"PRId64" dts:%"PRId64" f_pts:%"PRId64" duration:%"PRId64" space:%d \n",out_pkt->pts,out_pkt->dts,frame->pts,out_pkt->duration);
                //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&2 \n");
                if (out_pkt->data!=NULL) {

                  //在调整帧率的时候需求调整这个值enc->framerate/dec->framerate，


                  /**
                   *
                   *在使用hevc_nvenc编码时，直接使用encodec后out_pkt的pts和dts,省去处理b帧和I帧及顺序问题,不会出现视频卡顿问题.
                   *
                   *
                   */ 


                  //处理encodec后的packet的dts是负数，且远小于pts的情况，如：pts为正数，而dts是-3003的情况
                  if(out_pkt->dts<0){

                    if(output_streams[stream_mapping[pkt->stream_index]]->min_pts_dts==0)output_streams[stream_mapping[pkt->stream_index]]->min_pts_dts=out_pkt->pts-out_pkt->dts;

                    if(out_pkt->pts-out_pkt->dts<output_streams[stream_mapping[pkt->stream_index]]->min_pts_dts)output_streams[stream_mapping[pkt->stream_index]]->min_pts_dts=out_pkt->pts-out_pkt->dts;


                  }
                  ///out_pkt->dts=out_pkt->dts+output_streams[stream_mapping[pkt->stream_index]]->min_pts_dts;
                  ///out_pkt->duration=1;//pkt->duration;//out_pkd.duration;
                  //av_packet_rescale_ts(out_pkt,input_streams[stream_mapping[pkt->stream_index]]->st->time_base,output_streams[stream_mapping[pkt->stream_index]]->st->time_base);
                  //printf("dec_frame:pts:%"PRId64" dts:%"PRId64" duration %d base_time:{%d %d} delay:%f  mod: %d\n",out_pkt->pts,out_pkt->dts, out_pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den,out_pkt->dts%8);
                  av_packet_rescale_ts(out_pkt,(*enc_ctx)->time_base,output_streams[stream_mapping[pkt->stream_index]]->st->time_base);
                  ///out_pkt->duration-=1;

                  //为了避免encodec后的packet的dts出现与上一帧重复的情况，对于当前帧小于或者等于上一帧,用上一帧加一替代。
                  if(output_streams[stream_mapping[pkt->stream_index]]->current_dts>=out_pkt->dts){

                    /* dts 已经追平 pts，无法再递增：丢弃该包，避免 muxer 报 pts < dts 或 dts 非单调 */
                    if(output_streams[stream_mapping[pkt->stream_index]]->current_dts>=out_pkt->pts){
                      av_log(NULL,AV_LOG_DEBUG,"drop video pkt: pts:%"PRId64" dts:%"PRId64"\n",out_pkt->pts,out_pkt->dts);
                      av_packet_unref(out_pkt);
                      continue;
                    }
                    out_pkt->dts=output_streams[stream_mapping[pkt->stream_index]]->current_dts+1;

                  }

                  output_streams[stream_mapping[pkt->stream_index]]->current_dts=out_pkt->dts;


                  //printf("dec_frame2:pts:%"PRId64" dts:%"PRId64" duration %d base_time:{%d %d} delay:%f  mod: %d\n",out_pkt->pts,out_pkt->dts, out_pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den,out_pkt->dts%8);


                }
                //输出流
                ret_enc=(*handle_interleaved_write_frame)(pkt,out_pkt,frame,dec_ctx,enc_ctx,fmt_ctx,ofmt_ctx,input_streams,stream_mapping,output_streams);
                if(ret_enc<0){
                  //printf("$$$$$$$$$$$$$$$$$$$$$$$$$\n");
                  av_log(NULL,AV_LOG_ERROR,"interleaved write error:%d\n",ret_enc);
                }
                exit;
                break;

              }
            }

            //         return ;//0;
          }else{
            //        return ;//1;
          }
          av_packet_free(&pkt);

        }
        av_packet_free(&out_pkt);
        av_frame_free(&frame);
      }





    /*  all_subtitle_logo_native_video_codec_func
     * 支持ass,srt和位图字幕 
     *
     * AVPacket *pkt,
     * AVPacket *out_pkt,
     * AVFrame *frame,
     * AVCodecContext *dec_ctx,
     * AVCodecContext **enc_ctx,
     * AVFormatContext *fmt_ctx,
     * AVFormatContext *ofmt_ctx,
     * int out_stream_index,
     * int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *,OutputStream **),
     * int *stream_mapping,
     * AVFilterGraph **filter_graph,
     * AVFilterContext **mainsrc_ctx,
     * AVFilterContext **subtitle_ctx,
     * AVFilterContext **logo_ctx,
     * AVFilterContext **resultsink_ctx,
     * FilterGraph *filter_graph_des,
     * OutputStream **output_streams  
     *
     * 
     **/





