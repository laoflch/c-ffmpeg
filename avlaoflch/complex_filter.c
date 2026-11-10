/*
 * Copyright (c) 2013 Stefano Sabatini
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

/**
 * @file
 * libavformat/libavcodec demuxing and muxing API example.
 *
 * Remux streams from one container format to another.
 * @example remuxing.c
 */
//#include <ass/ass.h>

#include <libavutil/timestamp.h>
#include <libavutil/fifo.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/bprint.h>
#include <libavutil/time.h>//必须引入，否则返回值int64_t无效，默认返回int,则会出现负值情况
#include <libavutil/audio_fifo.h>
#include <libavutil/hwcontext.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
//#include <libavfilter/drawutils.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <stdio.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <ass/ass.h>
#include <ass/ass_types.h>

#include <string.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/parseutils.h>
#include "complex_filter.h"
#include "subtitle.h"
//#define have_clock_gettime 1
//#include <sys/time.h> //需要引入sys/time.h的库文件，不然av_gettime_relative返回的时间长度大于int64_t，将返回付值,相减会出现混乱
//#include "ffmpeg.h"
//
//
#define R 0
#define G 1
#define B 2
#define A 3
#define AR(c)  ( (c)>>24)
#define AG(c)  (((c)>>16)&0xFF)
#define AB(c)  (((c)>>8) &0xFF)
#define AA(c)  ((0xFF-(c)) &0xFF)

const static enum AVPixelFormat studio_level_pix_fmts[] = {
    AV_PIX_FMT_YUV444P,  AV_PIX_FMT_YUV422P,  AV_PIX_FMT_YUV420P,
    AV_PIX_FMT_YUV411P,  AV_PIX_FMT_YUV410P,
    AV_PIX_FMT_YUV440P,
    AV_PIX_FMT_NONE
};

//static enum AVPixelFormat hw_pix_fmt;
enum { RED = 0, GREEN, BLUE, ALPHA };
//InputStream **input_streams = NULL;
//int        nb_input_streams = 0;
//OutputStream **output_streams = NULL;
//int        nb_output_streams = 0;

static int decode_interrupt_cb(void *ctx)
{

  //printf("intrrupt for input steam");
    return 0;

}

const AVIOInterruptCB int_cb = { decode_interrupt_cb, NULL };

static int attachment_is_font(AVStream *st);


//extern ff_vf_fade2;
//extern void ff_draw_color(FFDrawContext *draw, FFDrawColor *color, const uint8_t rgba[4]);

static enum AVPixelFormat get_hw_format(AVCodecContext *ctx,
                                        const enum AVPixelFormat *pix_fmts){
    /*const enum AVPixelFormat *p;

    for (p = pix_fmts; *p != -1; p++) {
        if (*p == hw_pix_fmt)
            return *p;
    }

    fprintf(stderr, "Failed to get HW surface format.\n");
    return AV_PIX_FMT_NONE;*/
  if(ctx!=NULL){
    return AV_PIX_FMT_CUDA;

  }

  return AV_PIX_FMT_NONE;

}
void *grow_array(void *array, int elem_size, int *size, int new_size)
{
    if (new_size >= INT_MAX / elem_size) {
        av_log(NULL, AV_LOG_ERROR, "Array too big.\n");
        return array;
    }
    if (*size < new_size) {
        uint8_t *tmp = av_realloc_array(array, new_size, elem_size);
        if (!tmp)
            return array;
        memset(tmp + *size*elem_size, 0, (new_size-*size) * elem_size);
        *size = new_size;
        //av_free(array);
        return tmp;
    }
    return array;
}

TaskHandleProcessInfo *task_handle_process_info_alloc(){
    TaskHandleProcessInfo *info = av_mallocz(sizeof(*info));
    if (!info)
        return NULL;

    info->control        = av_mallocz(sizeof(*info->control));
    info->encodec_para   = av_mallocz(sizeof(*info->encodec_para));
    info->push_rtsp_para = av_mallocz(sizeof(*info->push_rtsp_para));
    if (!info->control || !info->encodec_para || !info->push_rtsp_para) {
        av_freep(&info->control);
        av_freep(&info->encodec_para);
        av_freep(&info->push_rtsp_para);
        av_freep(&info);
        return NULL;
    }

    info->video_codec_id = AV_CODEC_ID_H264;
    info->audio_codec_id = AV_CODEC_ID_AAC;

    info->control->task_cancel=false;
    info->control->seek_time=0;
    info->control->task_pause=false;
    info->control->current_seek_pos_time=0;
    info->control->subtitle_time_offset=0;
    info->control->subtitle_charenc=NULL;
    info->control->current_running_status=0;

    return info;
}
void task_handle_process_info_free(TaskHandleProcessInfo *info){
    if(!info)
        return;
    av_freep(&info->control);
    av_freep(&info->encodec_para);
    av_freep(&info->push_rtsp_para);
    av_freep(&info);
}

/* 统一输入流起始时间戳：优先使用流自身的 start_time，
 * 流未提供时回退到容器 start_time（换算到流时间基），否则为 0。
 */
void timestamp_init_input_stream(InputStream *ist, AVFormatContext *ic)
{
    int64_t start;

    if (!ist || !ist->st)
        return;

    start = ist->st->start_time;
    if (start == AV_NOPTS_VALUE) {
        start = (ic && ic->start_time != AV_NOPTS_VALUE)
            ? av_rescale_q(ic->start_time, AV_TIME_BASE_Q, ist->st->time_base)
            : 0;
    }
    ist->start_pts = start;
    ist->start_dts = start;
}

/* 计算输出流首帧在解码时间基下的偏移，用于把输出 PTS 归零。 */
static int64_t timestamp_start_frame_pts(OutputStream *ost, const InputStream *ist)
{
    if (!ost || !ist || !ist->st || !ist->dec_ctx)
        return 0;

    if (ost->start_frame_pts == 0 && ist->start_pts != 0)
        ost->start_frame_pts = av_rescale_q(ist->start_pts, ist->st->time_base, ist->dec_ctx->time_base);

    return ost->start_frame_pts;
}

/* 视频/音频线程统一入口：把帧 PTS 归一化为从 0 开始。 */
void timestamp_normalize_frame(AVFrame *frame, OutputStream *ost, const InputStream *ist)
{
    if (!frame || frame->pts == AV_NOPTS_VALUE)
        return;

    frame->pts -= timestamp_start_frame_pts(ost, ist);
}

void free_input_streams(InputStream **input_streams, int count)
{
    if (!input_streams)
        return;

    for (int i = 0; i < count; i++) {
        InputStream *ist = input_streams[i];
        if (!ist)
            continue;

        if (ist->dec_ctx) {
            av_buffer_unref(&ist->dec_ctx->hw_frames_ctx);
            av_buffer_unref(&ist->dec_ctx->hw_device_ctx);
            avcodec_free_context(&ist->dec_ctx);
        }
        av_dict_free(&ist->decoder_opts);
        av_freep(&input_streams[i]);
    }
}

void free_output_streams(OutputStream **output_streams, int count)
{
    if (!output_streams)
        return;

    for (int i = 0; i < count; i++) {
        OutputStream *ost = output_streams[i];
        if (!ost)
            continue;

        avcodec_free_context(&ost->enc_ctx);
        av_dict_free(&ost->encoder_opts);
        av_dict_free(&ost->sws_dict);
        av_dict_free(&ost->swr_opts);
        av_dict_free(&ost->resample_opts);
        av_fifo_freep(&ost->muxing_queue);
        av_audio_fifo_free(ost->audio_fifo);
        av_freep(&output_streams[i]);
    }
}
void log_packet(const AVFormatContext *fmt_ctx, const AVPacket *pkt, const char *tag)
{
 
 //printf("#######224222##########\n");
 //printf("#######334333##########\n");
    AVRational *time_base = &fmt_ctx->streams[pkt->stream_index]->time_base;

        av_log(NULL, AV_LOG_DEBUG,"%s: pts:%s pts_time:%s dts:%s dts_time:%s duration:%s duration_time:%s time_base:{%d %d} stream_index:%d\n",
           tag,
           av_ts2str(pkt->pts), av_ts2timestr(pkt->pts, time_base),
           av_ts2str(pkt->dts), av_ts2timestr(pkt->dts, time_base),
           av_ts2str(pkt->duration), av_ts2timestr(pkt->duration, time_base),
           time_base->den,time_base->num,
           pkt->stream_index);



}
void log_packet2(const AVFormatContext *fmt_ctx, const AVPacket *pkt, const char *tag, int64_t start)
{
 
 
    AVRational *time_base = &fmt_ctx->streams[pkt->stream_index]->time_base;
int64_t current_timestap=av_gettime_relative();
//printf("#######224222########## %"PRId64"\n",start);

        av_log(NULL, AV_LOG_DEBUG,"%s: pts:%s pts_time:%s dts:%s dts_time:%s duration:%s duration_time:%s time_base:{%d %d} stream_index:%d pass_time:%s \n",
           tag,
           av_ts2str(pkt->pts), av_ts2timestr(pkt->pts, time_base),
           av_ts2str(pkt->dts), av_ts2timestr(pkt->dts, time_base),
           av_ts2str(pkt->duration), av_ts2timestr(pkt->duration, time_base),
           time_base->den,time_base->num,
           pkt->stream_index,av_ts2timestr(current_timestap-start, &AV_TIME_BASE_Q));

 //printf("#######334333##########\n");

}
OutputStream *new_output_stream(AVFormatContext *oc,  int output_stream_index,bool hw,int codec_type,enum AVCodecID codec_id,OutputStream **output_streams )
{
    OutputStream *ost;
    //AVStream *st = avformat_new_stream(oc, NULL);
    AVStream *st = oc->streams[output_stream_index];

    AVCodecParameters *par = st->codecpar;

    int idx      = oc->nb_streams - 1, ret = 0;
    const char *bsfs = NULL, *time_base = NULL;
    char *next, *codec_tag = NULL;
    double qscale = -1;
    //int i;


    
    if (!(ost = av_mallocz(sizeof(*ost))))
        return NULL;

    //ost->file_index = nb_output_files - 1;
    ost->index      = idx;
    ost->st         = st;
    ost->forced_kf_ref_pts = AV_NOPTS_VALUE;

    ost->audio_fifo   = NULL;
    ost->current_dts  = -1;
    ost->min_pts_dts  = 0;
    ost->start_frame_pts = 0;

    //if(codec_type== AVMEDIA_TYPE_AUDIO&&if_audio_fifo){
    //ost->audio_fifo=av_mallocz(sizeof(AVAudioFifo *));
    //};
   //oc->streams[1]->codecpar-> 
    //st->codecpar->codec_type = codec_type;
    //printf("encodec_id:%d",codec_id);
    //
   if (codec_type== AVMEDIA_TYPE_VIDEO && hw){

av_log(NULL, AV_LOG_DEBUG,"codec_id:%d hevc:%d h264:%d \n",codec_id,AV_CODEC_ID_HEVC,AV_CODEC_ID_H264);
          switch(codec_id){
            case AV_CODEC_ID_HEVC:


//printf("##############3")
               ost->enc = avcodec_find_encoder_by_name("hevc_nvenc");
               break;
            case AV_CODEC_ID_H264:

               ost->enc = avcodec_find_encoder_by_name("h264_nvenc");
               break;

            default:
               ost->enc = avcodec_find_encoder(codec_id);

          }


           // ost->enc = avcodec_find_encoder_by_name("hevc_nvenc");
   //ost->enc_ctx->thread_count=6;
   //av_log(ost->enc_ctx, AV_LOG_INFO, "codec capabilities:%d",ost->enc_ctx->codec->capabilities);
   //ost->enc_ctx->active_thread_type=FF_THREAD_SLICE;
    }else if (codec_type== AVMEDIA_TYPE_VIDEO){
        switch(codec_id){
          case AV_CODEC_ID_H264:
            ost->enc = avcodec_find_encoder_by_name("libx264");
            break;
          default:
            ost->enc = avcodec_find_encoder(codec_id);
        }
    }else if (codec_type== AVMEDIA_TYPE_AUDIO){
        if (hw){
          ost->enc = avcodec_find_encoder_by_name("aac");
        }else{
          //CPU 推流优先使用 libfdk_aac，找不到时回退到 FFmpeg 原生 aac
          ost->enc = avcodec_find_encoder_by_name("libfdk_aac");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder_by_name("aac");
        }
        if (!ost->enc)
          ost->enc = avcodec_find_encoder(codec_id);
    }else{
        ost->enc = avcodec_find_encoder(codec_id);
    }
    if (!ost->enc) {
        av_log(NULL, AV_LOG_ERROR, "Could not find encoder\n");
        av_freep(&ost);
        return NULL;
    }

    ost->enc_ctx = avcodec_alloc_context3(ost->enc);
    if (!ost->enc_ctx) {
        av_log(NULL, AV_LOG_ERROR, "Could not allocate encoder context\n");
        av_freep(&ost);
        return NULL;
    }

    ret = avcodec_parameters_to_context(ost->enc_ctx, par);
    if (ret < 0){
        av_log(NULL, AV_LOG_ERROR, "Could not copy codec parameters to encoder context: %d\n", ret);
        avcodec_free_context(&ost->enc_ctx);
        av_freep(&ost);
        return NULL;
    }
    if (codec_type== AVMEDIA_TYPE_VIDEO||codec_type== AVMEDIA_TYPE_AUDIO){
       ost->enc_ctx->thread_count = hw ? 16 : 8;
       ost->enc_ctx->thread_type = hw ? FF_THREAD_FRAME : FF_THREAD_SLICE;
       av_dict_set(&(ost->encoder_opts),"threads", hw ? "16" : "8", 0);
    }

    output_streams[output_stream_index] = ost;
    return ost;
}



int simple_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams){

//AVFrame *frame;

  if(pkt!=NULL){

  //  AVFrame *frame;
    //frame = av_frame_alloc();
   // if (!frame) {
    //    fprintf(stderr, "Could not allocate video frame\n");
     //   return 1;
    //}
//必须初始化frame的format,width,height
  //  frame->format = dec_ctx->pix_fmt;
   // frame->width  = dec_ctx->width;
    //frame->height = dec_ctx->height;
    //
    
//AVStream *in_stream  = fmt_ctx->streams[pkt->stream_index];

        //out_pkt->stream_index = out_stream_index;
        //
  //     printf("out_pkt stream_index:%d\n",pkt->stream_index); 
 //       out_pkt->stream_index=pkt->stream_index;
  //      AVStream *out_stream = ofmt_ctx->streams[out_pkt->stream_index];

    

    int ret;
 /*ret = av_frame_get_buffer(frame, 0);
    if (ret < 0) {
        fprintf(stderr, "Could not allocate the video frame data\n");
        return 1;
   }*/

   // ret=avcodec_receive_frame(dec_ctx,frame);

    //if(ret>=0){
     // if (frame->pts==AV_NOPTS_VALUE){
      //  frame->pts=frame->best_effort_timestamp;

       // printf("set video pts %"PRId64"\n",frame->pts);
      //}

    //}

 //printf("stream time base5-1:{%d %d} i:%d\n",input_streams[pkt->stream_index]->dec_ctx->time_base.den,input_streams[pkt->stream_index]->dec_ctx->time_base.num,pkt->stream_index);
 //
 //dec_ctx->time_base=in_stream->time_base;
 // printf("dec time base:{%d %d}",dec_ctx->time_base.den,dec_ctx->time_base.num);

  av_log(NULL, AV_LOG_DEBUG,"dec time base:{%d %d}",dec_ctx->time_base.den,dec_ctx->time_base.num);
    ret = avcodec_send_packet(dec_ctx, pkt);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Error sending a packet for decoding %d \n",ret);
        return 1;
    }
//dec_ctx->time_base=in_stream->time_base;
    //av_packet_unref(pkt);
//printf("stream time base5-2:{%d %d} i:%d\n",input_streams[pkt->stream_index]->dec_ctx->time_base.den,input_streams[pkt->stream_index]->dec_ctx->time_base.num,pkt->stream_index);

    while (ret >= 0) {
        ret = avcodec_receive_frame(dec_ctx, frame);
 
      if (ret == AVERROR(EAGAIN)) {
break; 
      }
else if( ret == AVERROR_EOF){
    break; 
      }
        else if (ret < 0) {
            av_log(NULL, AV_LOG_ERROR, "Error during decoding %d \n ",ret);
        break ;
        }
//log_packet(fmt_ctx, pkt, "out-1");    /* send the frame to the encoder */
    if (frame!=NULL)
        av_log(NULL, AV_LOG_DEBUG,"Send frame %"PRId64" size %"PRId64" aspect{%d %d} \n", frame->pts,frame->linesize,frame->sample_aspect_ratio.den,frame->sample_aspect_ratio.num);
  
    //frame->pict_type=AV_PICTURE_TYPE_NONE;//解决specified frame type (3) at 358 is not compatible with keyframe interval问题
    
     
    
    int ret_enc = avcodec_send_frame(*enc_ctx, frame);
//printf("return code %d",ret_enc);
    if (ret_enc < 0) {
        av_log(NULL, AV_LOG_ERROR, "Error sending a frame for encoding %d \n",ret_enc);
        continue;
    }

    while (ret_enc >= 0) {
        ret_enc = avcodec_receive_packet(*enc_ctx, out_pkt);
//printf("%s: pts:%"PRId64,"out_pkt",out_pkt->pts);
//printf("%s: dts:%"PRId64,"out_pkt",out_pkt->dts);
          if (ret_enc == AVERROR(EAGAIN)) {
        //printf("$$$$$$$222222$$$$$$$$$$");
 //printf("pkt_out size : %d \n",out_pkt->size);

break;

      }
else if( ret_enc == AVERROR_EOF){
            break;
      }
        else if (ret_enc < 0) {
            av_log(NULL, AV_LOG_ERROR, "Error during encoding\n");
            return 1;
        }
if (out_pkt->data!=NULL) {
      av_packet_rescale_ts(out_pkt,output_streams[stream_mapping[pkt->stream_index]]->enc_ctx->time_base,input_streams[stream_mapping[pkt->stream_index]]->st->time_base);
      }
    //输出流
    //
    ret_enc=(*handle_interleaved_write_frame)(pkt,out_pkt,frame,dec_ctx,enc_ctx,fmt_ctx,ofmt_ctx,stream_mapping);
    if(ret_enc<0){
        av_log(NULL, AV_LOG_ERROR,"interleaved write error:%d",ret_enc);
        return ret_enc;
    }

    }


    
    }
    return 0;
  }else{
      return 1;
  } 

}

int config_input(AssContext *ass, int format,int w,int h)
{
    //AssContext *ass = inlink->dst->priv;
//printf("alpha flags:%d\n",ass->alpha);
//
    //这个ff_draw_init必须注销，不然会出现ass_frame_render出现空指针的段错误
    //ff_draw_init(&ass->draw, format, ass->alpha ? FF_DRAW_PROCESS_ALPHA : 0);
//printf("@@@@@@@@@@@@@@@@@@@@@@@235 %d %d %d %d \n",w,h,FFMIN(INT_MAX, SIZE_MAX)/h,ass->renderer);
//ass_set_storage_size(ass->renderer, w, h);
    ass_set_frame_size(ass->renderer, w, h);

//printf("@@@@@@@@@@@@@@@@@@@@@@@235 %d %d \n",13,ass->renderer);
//
//sleep(5);
//
av_log(NULL, AV_LOG_DEBUG,"ass size %d %d %d %d  \n",ass->original_h,ass->original_w,h,w);
    if (ass->original_w && ass->original_h) {
        ass_set_aspect_ratio(ass->renderer, (double)w / h,
                             (double)ass->original_w / ass->original_h);
       
#if LIBASS_VERSION > 0x01010000
        ass_set_storage_size(ass->renderer, ass->original_w, ass->original_h);
    } else {
 //printf("@@@@@@@@@@@@@@@@@@@@@@@235 %d %d \n",14,ass->renderer);
        ass_set_storage_size(ass->renderer, w, h);
#endif
    }

//printf("@@@@@@@@@@@@@@@@@@@@@@@2352 %d %d \n",14,ass->renderer);

    //if (ass->shaping != -1)
     //   ass_set_shaper(ass->renderer, ass->shaping);

    return 0;
}

int simple_interleaved_write_frame_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int *stream_mapping,OutputStream **output_streams){

 AVStream *out_stream;
 int ret;
//log_packet(ofmt_ctx, out_pkt, "in-2")
//
//;
//printf("out pts: %"PRId64" \n", pkt->pts); 
 //pkt->stream_index = stream_mapping[pkt->stream_index];
       // out_stream = ofmt_ctx->streams[pkt->stream_index];

        out_pkt->stream_index=stream_mapping[pkt->stream_index];
 out_stream = ofmt_ctx->streams[out_pkt->stream_index];

//printf("origign_pts:%"PRId64" origign_dts:%"PRId64" origign_duration:%"PRId64" pkt->stream_index: %d out_pkt->stream_index: %d \n",out_pkt->pts,out_pkt->dts,out_pkt->duration,pkt->stream_index,(*enc_ctx)->time_base.den);
       // out_pkt->pts = av_rescale_q_rnd(out_pkt->pts, input_streams[pkt->stream_index]->st->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
        //out_pkt->dts = av_rescale_q_rnd(out_pkt->dts, input_streams[pkt->stream_index]->st->time_base, out_stream->time_base, AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);
        //out_pkt->duration = av_rescale_q_rnd(out_pkt->duration, input_streams[pkt->stream_index]->st->time_base,  out_stream->time_base,AV_ROUND_NEAR_INF|AV_ROUND_PASS_MINMAX);



//printf("################################4\n");
        //out_pkt->pos=origin_pos;
         //printf("########77777########%d %d\n",out_pkt->stream_index,stream_mapping[out_pkt->stream_index]);
      //av_packet_rescale_ts(out_pkt,in_stream->time_base, out_stream->time_base);
      av_packet_rescale_ts(out_pkt,(*enc_ctx)->time_base,out_stream->time_base);

        //out_pkt->pos = -1;
        //out_pkt-
         log_packet(ofmt_ctx, out_pkt, "out");

        ret = av_interleaved_write_frame(ofmt_ctx, out_pkt);
        if (ret < 0) {
            av_log(NULL, AV_LOG_ERROR, "Error muxing packet\n");
 //av_packet_unref(pkt);
        av_packet_unref(pkt);
        av_packet_unref(out_pkt);
       // av_frame_unref(frame);


return ret;
  //          break;
        }
//}  
        av_packet_unref(pkt);
        av_packet_unref(out_pkt);
        //av_frame_unref(frame);

        return 0;

}

av_cold int init_subtitles( AssContext *ass )
{
    int j, ret, sid;
    int k = 0;
    AVDictionary *codec_opts = NULL;
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec_ctx = NULL;
    AVCodec *dec = NULL;
    const AVCodecDescriptor *dec_desc;
    AVStream *st;
    AVPacket pkt;
    //AssContext *ass = (AssContext *)av_malloc(sizeof(AssContext));

    /* Init libass */
    //ret = init(ass);

    //if (ret < 0)
     //   return ret;
    ass->track = ass_new_track(ass->library);
    if (!ass->track) {
        av_log(NULL, AV_LOG_ERROR, "Could not create a libass track\n");
        return AVERROR(EINVAL);
    }

    /* Open subtitles file */
    ret = avformat_open_input(&fmt, ass->filename, NULL, NULL);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Unable to open %s\n", ass->filename);
        goto end;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0)
        goto end;

    /* Locate subtitles stream */
    if (ass->stream_index < 0)
        ret = av_find_best_stream(fmt, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
    else {
        ret = -1;
        if (ass->stream_index < fmt->nb_streams) {
            for (j = 0; j < fmt->nb_streams; j++) {
                if (fmt->streams[j]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                    if (ass->stream_index == k) {
                        ret = j;
                        break;
                    }
                    k++;
                }
            }
        }
    }

    if (ret < 0) {

        av_log(NULL, AV_LOG_ERROR, "Unable to locate subtitle stream in %s\n",
               ass->filename);
        goto end;
    }
    sid = ret;
    st = fmt->streams[sid];

    /* Load attached fonts */
    for (j = 0; j < fmt->nb_streams; j++) {
        AVStream *st = fmt->streams[j];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT &&
            attachment_is_font(st)) {
            const AVDictionaryEntry *tag = NULL;
            tag = av_dict_get(st->metadata, "filename", NULL,
                              AV_DICT_MATCH_CASE);

            if (tag) {
                av_log(NULL, AV_LOG_DEBUG, "Loading attached font: %s\n",
                       tag->value);
                ass_add_font(ass->library, tag->value,
                             st->codecpar->extradata,
                             st->codecpar->extradata_size);
            } else {
                av_log(NULL, AV_LOG_WARNING,
                       "Font attachment has no filename, ignored.\n");
            }
        }
    }

    /* Initialize fonts */
    ass_set_fonts(ass->renderer, NULL, NULL, 1, NULL, 1);

    /* Open decoder */
    dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        av_log(NULL, AV_LOG_ERROR, "Failed to find subtitle codec %s\n",
               avcodec_get_name(st->codecpar->codec_id));
        return AVERROR(EINVAL);
    }
    dec_desc = avcodec_descriptor_get(st->codecpar->codec_id);
    if (dec_desc && !(dec_desc->props & AV_CODEC_PROP_TEXT_SUB)) {
        av_log(NULL, AV_LOG_ERROR,
               "Only text based subtitles are currently supported\n");
        return AVERROR_PATCHWELCOME;
    }
    if (ass->charenc)
        av_dict_set(&codec_opts, "sub_charenc", ass->charenc, 0);
    if (LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(57,26,100))
        av_dict_set(&codec_opts, "sub_text_format", "ass", 0);

    dec_ctx = avcodec_alloc_context3(dec);
    if (!dec_ctx)
        return AVERROR(ENOMEM);

    ret = avcodec_parameters_to_context(dec_ctx, st->codecpar);
    if (ret < 0)
        goto end;

    /*
     * This is required by the decoding process in order to rescale the
     * timestamps: in the current API the decoded subtitles have their pts
     * expressed in AV_TIME_BASE, and thus the lavc internals need to know the
     * stream time base in order to achieve the rescaling.
     *
     * That API is old and needs to be reworked to match behaviour with A/V.
     */
    dec_ctx->pkt_timebase = st->time_base;

    ret = avcodec_open2(dec_ctx, NULL, &codec_opts);
    if (ret < 0)
        goto end;

    if (ass->force_style) {
        char **list = NULL;
        char *temp = NULL;
        char *ptr = av_strtok(ass->force_style, ",", &temp);
        int i = 0;
        while (ptr) {
            av_dynarray_add(&list, &i, ptr);
            if (!list) {
                ret = AVERROR(ENOMEM);
                goto end;
            }
            ptr = av_strtok(NULL, ",", &temp);
        }
        av_dynarray_add(&list, &i, NULL);
        if (!list) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        ass_set_style_overrides(ass->library, list);
        av_free(list);
    }
    /* Decode subtitles and push them into the renderer (libass) */
    if (dec_ctx->subtitle_header)
        ass_process_codec_private(ass->track,
                                  dec_ctx->subtitle_header,
                                  dec_ctx->subtitle_header_size);
    av_init_packet(&pkt);
    pkt.data = NULL;
    pkt.size = 0;


    while (av_read_frame(fmt, &pkt) >= 0) {
        int i, got_subtitle;
        AVSubtitle sub = {0};

        if (pkt.stream_index == sid) {
            ret = avcodec_decode_subtitle2(dec_ctx, &sub, &got_subtitle, &pkt);
            if (ret < 0) {
                av_log(NULL, AV_LOG_WARNING, "Error decoding: %s (ignored)\n",
                       av_err2str(ret));
            } else if (got_subtitle) {
                const int64_t start_time = av_rescale_q(sub.pts, AV_TIME_BASE_Q, av_make_q(1, 1000));
                const int64_t duration   = sub.end_display_time;
                for (i = 0; i < sub.num_rects; i++) {
                    char *ass_line = sub.rects[i]->ass;
                    if (!ass_line)
                        break;
                    if (LIBAVCODEC_VERSION_INT < AV_VERSION_INT(57,25,100))
                        ass_process_data(ass->track, ass_line, strlen(ass_line));
                    else
                        ass_process_chunk(ass->track, ass_line, strlen(ass_line),
                                          start_time, duration);
                }
            }
        }
        av_packet_unref(&pkt);
        avsubtitle_free(&sub);
    }

end:
    av_dict_free(&codec_opts);
    avcodec_close(dec_ctx);
    avcodec_free_context(&dec_ctx);
    avformat_close_input(&fmt);
    return ret;
}

av_cold int init_ass(AssContext *ass)
{
    //AssContext *ass = ctx->priv;
    //int ret = init(ass);

    //if (ret < 0)
    //    return ret;

    /* Initialize fonts */
    ass_set_fonts(ass->renderer, NULL, "sans-serif", ASS_FONTPROVIDER_AUTODETECT, NULL, 1);

 ass->track = ass_read_file(ass->library, ass->filename, NULL);
 
//printf("set fonts:%d \n",ass->renderer);
 if (!ass->track) {
        av_log(ass, AV_LOG_ERROR,
               "Could not create a libass track when reading file '%s'\n",
               ass->filename);
        return AVERROR(EINVAL);
    }


       return 0;
}

static const int ass_libavfilter_log_level_map[] = {
    [0] = AV_LOG_FATAL,     /* MSGL_FATAL */
    [1] = AV_LOG_ERROR,     /* MSGL_ERR */
    [2] = AV_LOG_WARNING,   /* MSGL_WARN */
    [3] = AV_LOG_WARNING,   /* <undefined> */
    [4] = AV_LOG_INFO,      /* MSGL_INFO */
    [5] = AV_LOG_INFO,      /* <undefined> */
    [6] = AV_LOG_VERBOSE,   /* MSGL_V */
    [7] = AV_LOG_DEBUG,     /* MSGL_DBG2 */
};
static const char * const font_mimetypes[] = {
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-ttf",
    NULL
};


static int attachment_is_font(AVStream * st)
{
    const AVDictionaryEntry *tag = NULL;
    int n;

    tag = av_dict_get(st->metadata, "mimetype", NULL, AV_DICT_MATCH_CASE);

    if (tag) {
        for (n = 0; font_mimetypes[n]; n++) {
            if (av_strcasecmp(font_mimetypes[n], tag->value) == 0)
                return 1;
        }
    }
    return 0;
}

static void ass_log(int ass_level, const char *fmt, va_list args, void *ctx)
{
  //printf("libasss:");
  //vprintf(fmt, args);
  //printf("\n");
  
    const int ass_level_clip = av_clip(ass_level, 0,
        FF_ARRAY_ELEMS(ass_libavfilter_log_level_map) - 1);
    const int level = ass_libavfilter_log_level_map[ass_level_clip];

    av_vlog(ctx, level, fmt, args);
    av_log(ctx, level, "\n");
}

av_cold int init(AssContext *ass)
{
    //AssContext *ass = ctx->priv;

    if (!ass->filename) {
        av_log(NULL, AV_LOG_ERROR, "No filename provided!\n");
        return AVERROR(EINVAL);
    }

    ass->library = ass_library_init();
    if (!ass->library) {
        av_log(NULL, AV_LOG_ERROR, "Could not initialize libass.\n");
        return AVERROR(EINVAL);
    }

    ass_set_message_cb(ass->library, ass_log, NULL);
   
    ass_set_fonts_dir(ass->library, ass->fontsdir);
    ass_set_extract_fonts(ass->library, 1);
//printf("$$$$#$$$$#$$$$#------------$$$$#$$$#\n");
    ass->renderer = ass_renderer_init(ass->library);
    if (!ass->renderer) {
        av_log(NULL, AV_LOG_ERROR, "Could not initialize libass renderer.\n");
        return AVERROR(EINVAL);
    }

    return 0;
}
// FIFO中可读数据小于编码器帧尺寸，则继续往FIFO中写数据
AVFrame* get_frame_from_jpeg_or_png_file2(const char *filename,AVRational *logo_tb,AVRational *logo_fr){
    int ret = 0;

    AVDictionary *format_opts = NULL;
    av_dict_set(&format_opts, "probesize", "5000000", 0);
    AVFormatContext *format_ctx = NULL;
    if ((ret = avformat_open_input(&format_ctx, filename, NULL, &format_opts)) != 0) {
        av_log(NULL, AV_LOG_ERROR,"Error: avformat_open_input failed \n");
        return NULL;
    }
    avformat_find_stream_info(format_ctx,NULL);

    *logo_tb = format_ctx->streams[0]->time_base;
    *logo_fr = av_guess_frame_rate(format_ctx, format_ctx->streams[0], NULL);

    //打开解码器
    AVCodecContext *av_codec_ctx = avcodec_alloc_context3(NULL);
    ret = avcodec_parameters_to_context(av_codec_ctx, format_ctx->streams[0]->codecpar);
    if (ret < 0){
        av_log(NULL, AV_LOG_ERROR,"error code %d \n",ret);
        avformat_close_input(&format_ctx);
        return NULL;
    }

    AVDictionary *codec_opts = NULL;
    av_dict_set(&codec_opts, "sub_text_format", "ass", 0);
    AVCodec *codec = avcodec_find_decoder(av_codec_ctx->codec_id);
    if(!codec){
        av_log(NULL, AV_LOG_ERROR,"codec not supported: %d \n",av_codec_ctx->codec_id);
        return NULL;
    }
    if ((ret = avcodec_open2(av_codec_ctx, codec, NULL)) < 0) {
        av_log(NULL, AV_LOG_ERROR,"open codec fail %d \n",ret);
        return NULL;
    }

    AVPacket *pkt=av_packet_alloc();
    //av_init_packet(&pkt);
    //pkt.data = NULL;
    //pkt.size = 0;

//printf("################## %d \n",&format_ctx);
    ret = av_read_frame(format_ctx, pkt);

    ret = avcodec_send_packet(av_codec_ctx, pkt);
    AVFrame *frame_2 = av_frame_alloc();
    ret = avcodec_receive_frame(av_codec_ctx, frame_2);

    //省略错误处理

    av_dict_free(&format_opts);
    av_dict_free(&codec_opts);

    return frame_2;
}
int hw_decoder_init(AVCodecContext *ctx, const enum AVHWDeviceType type){
    int err = 0;
    AVBufferRef *hwdevice = NULL;

    if ((err = av_hwdevice_ctx_create(&hwdevice, type,
                                      NULL, NULL, 0)) < 0) {
        av_log(NULL, AV_LOG_ERROR, "Failed to create specified HW device.\n");
        return err;
    }

    ctx->hw_device_ctx = av_buffer_ref(hwdevice);
    av_buffer_unref(&hwdevice);

    return err;
}
int set_hwframe_ctx(AVCodecContext *ctx, AVBufferRef *hw_device_ctx)
{
    AVBufferRef *hw_frames_ref;
    AVHWFramesContext *frames_ctx = NULL;
    int err = 0;
    if (!(hw_frames_ref = av_hwframe_ctx_alloc(hw_device_ctx))) {
        av_log(NULL, AV_LOG_ERROR, "Failed to create VAAPI frame context.\n");
        return -1;
    }

    frames_ctx = (AVHWFramesContext *)(hw_frames_ref->data);
    frames_ctx->format    = AV_PIX_FMT_CUDA;
    frames_ctx->sw_format = ctx->sw_pix_fmt;
    frames_ctx->width     = ctx->width;
    frames_ctx->height    = ctx->height;
    //frames_ctx->initial_pool_size = 100;
    if ((err = av_hwframe_ctx_init(hw_frames_ref)) < 0) {
        av_log(NULL, AV_LOG_ERROR, "Failed to initialize VAAPI frame context."
                "Error code: %s\n",av_err2str(err));
        av_buffer_unref(&hw_frames_ref);
        return err;
    }

    ctx->hw_frames_ctx = av_buffer_ref(hw_frames_ref);

    if (!ctx->hw_frames_ctx){

      //printf("9999999999999999999999999");
        err = AVERROR(ENOMEM);
    }
    av_buffer_unref(&hw_frames_ref);

    return err;
}

void filter_rgba( const AVFrame *frame,
                                        int slice_start, int slice_end,
                                        int do_alpha, int step,uint8_t *rgba_map,uint8_t *color_rgba,int factor)
{
    int i, j;
    const uint8_t r_idx  = rgba_map[R];
    const uint8_t g_idx  = rgba_map[G];
    const uint8_t b_idx  = rgba_map[B];
    const uint8_t a_idx  = rgba_map[A];
    const uint8_t *c = color_rgba;

    for (i = slice_start; i < slice_end; i++) {
        uint8_t *p = frame->data[0] + i * frame->linesize[0];
        for (j = 0; j < frame->width; j++) {

         // printf("origin: r(%d) g(%d) b(%d) a(%d)\n",p[r_idx],p[g_idx],p[b_idx],p[a_idx]);
//printf("color rgba: r(%d) g(%d) b(%d) a(%d)\n",c[r_idx],c[g_idx],c[b_idx],c[a_idx]);
//printf("move: (%x)c<<16(%x) 1<<15(%x)\n",c[r_idx],c[r_idx]<<16,1<<15);

#define INTERP(c_name, c_idx) av_clip_uint8(((c[c_idx]<<16) + ((int)p[c_name] - (int)c[c_idx]) * factor + (1<<15)) >> 16)
            p[r_idx] = INTERP(r_idx, 0);
            p[g_idx] = INTERP(g_idx, 1);
            p[b_idx] = INTERP(b_idx, 2);
            if (do_alpha)
                p[a_idx] = INTERP(a_idx, 3);

 //        printf("new: r(%d) g(%d) b(%d) a(%d)\n",p[r_idx],p[g_idx],p[b_idx],p[a_idx]);
            p += step;
        }
    }
}
int handle_logo_fade(AVFrame *frame,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames){
    //FadeContext s = (FadeContext)av_malloc(sizeof(FadeContext));
    //
   uint8_t rgba_map[4]={0,0,0,0};
    const AVPixFmtDescriptor *pixdesc = av_pix_fmt_desc_get(frame->format);

    int hsub = pixdesc->log2_chroma_w;
   // int vsub = pixdesc->log2_chroma_h;
   //
    uint64_t inner_serise=frame->pts%(2*duration_frames+interval_frames);
    int fade_per_frame = (1 << 16) / duration_frames; 

    int factor;

    //printf(" factor :%d %d %d", inner_serise,duration_frames,interval_frames);
    if (inner_serise<duration_frames){
        factor=inner_serise*fade_per_frame;

    }else if(inner_serise<(duration_frames+present_frames)&&inner_serise>=duration_frames){

        factor=duration_frames*fade_per_frame;
     
    }else if(inner_serise<(2*duration_frames+present_frames)&&inner_serise>=duration_frames+present_frames){

        factor=(2*duration_frames+present_frames-inner_serise)*fade_per_frame;


    }else if(inner_serise<(2*duration_frames+interval_frames+present_frames)&&inner_serise>=2*duration_frames+present_frames){

      
        factor=0;
    }

    //factor=duration_frames*fade_per_frame/2;

    //printf(" alpha factor: %d \n",factor);
   
    //int factor=360*fade_per_frame;
    int bpp = pixdesc->flags & AV_PIX_FMT_FLAG_PLANAR ?
             1 :
             av_get_bits_per_pixel(pixdesc) >> 3;
    int alpha = !!(pixdesc->flags & AV_PIX_FMT_FLAG_ALPHA);
    uint8_t is_packed_rgb = ff_fill_rgba_map(rgba_map, frame->format) >= 0;

    /* use CCIR601/709 black level for studio-level pixel non-alpha components */
    //unsigned int black_level =
     //       ff_fmt_is_in(frame->format, studio_level_pix_fmts) && !alpha ? 16 : 0;
    /* 32768 = 1 << 15, it is an integer representation
     * of 0.5 and is for rounding. */
    //unsigned int black_level_scaled = (black_level << 16) + 32768;
uint8_t color_rgba[4]={0,0,0,0};
int ret;
    ret=av_parse_color(color_rgba,"Black",-1,NULL);
    color_rgba[3]=0;

    if      (alpha) {   filter_rgba(frame, 1, frame->height, 1, 4,&rgba_map[0],&color_rgba[0],factor);
    }else if (bpp == 3){ filter_rgba(frame, 1, frame->height, 0, 3,&rgba_map[0],&color_rgba[0],factor); 
    }else if (bpp == 4) {filter_rgba(frame, 1, frame->height, 0, 4,&rgba_map[0],&color_rgba[0],factor); }

    return 0;
}




int init_audio_filters(const char *filters_descr,AVFilterContext **buffersink_ctx_point, AVFilterContext **buffersrc_ctx_point ,AVFilterGraph **filter_graph_point,AVCodecContext *dec_ctx,AVRational time_base,AVCodecContext *enc_ctx)
{
    char args[512];
    int ret = 0;
    const AVFilter *abuffersrc  = avfilter_get_by_name("abuffer");
    const AVFilter *abuffersink = avfilter_get_by_name("abuffersink");
    AVFilterContext *buffersrc_ctx;
    AVFilterContext *buffersink_ctx;
    AVFilterInOut *outputs = avfilter_inout_alloc();
    AVFilterInOut *inputs  = avfilter_inout_alloc();
    enum AVSampleFormat out_sample_fmts[] = { enc_ctx->sample_fmt, -1 };
    int64_t out_channel_layouts[] = { enc_ctx->channel_layout,-1 };
    int out_sample_rates[] = { enc_ctx->sample_rate, -1 };
    const AVFilterLink *outlink;
    //AVRational time_base = fmt_ctx->streams[audio_stream_index]->time_base;
    AVFilterGraph *filter_graph = avfilter_graph_alloc();
    if (!outputs || !inputs || !filter_graph) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    
    filter_graph->nb_threads=20;
    filter_graph->thread_type=FF_THREAD_FRAME;
    *filter_graph_point=filter_graph;
    /* buffer audio source: the decoded frames from the decoder will be inserted here. */
    if (!dec_ctx->channel_layout)
        dec_ctx->channel_layout = av_get_default_channel_layout(dec_ctx->channels);
    snprintf(args, sizeof(args),
            "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=0x%"PRIx64,
             time_base.num, time_base.den, dec_ctx->sample_rate,
             av_get_sample_fmt_name(dec_ctx->sample_fmt), dec_ctx->channel_layout);

    ret = avfilter_graph_create_filter(&buffersrc_ctx, abuffersrc, "in",
                                       args, NULL, filter_graph);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Cannot create audio buffer source\n");
        goto end;
    }

    /* buffer audio sink: to terminate the filter chain. */
    ret = avfilter_graph_create_filter(&buffersink_ctx, abuffersink, "out",
                                       NULL, NULL, filter_graph);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Cannot create audio buffer sink\n");
        goto end;
    }


    ret = av_opt_set_int_list(buffersink_ctx, "sample_fmts", out_sample_fmts,-1,AV_OPT_SEARCH_CHILDREN);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Cannot set output sample format\n");
        goto end;
    }

    ret = av_opt_set_int_list(buffersink_ctx, "channel_layouts", out_channel_layouts, -1,AV_OPT_SEARCH_CHILDREN);


    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Cannot set output channel layout\n");
        goto end;
    }

    ret = av_opt_set_int_list(buffersink_ctx, "sample_rates", out_sample_rates, -1,AV_OPT_SEARCH_CHILDREN);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Cannot set output sample rate\n");
        goto end;
    }


    /*
     * Set the endpoints for the filter graph. The filter_graph will
     * be linked to the graph described by filters_descr.
     */

    /*
     * The buffer source output must be connected to the input pad of
     * the first filter described by filters_descr; since the first
     * filter input label is not specified, it is set to "in" by
     * default.
     */
    outputs->name       = av_strdup("in");
    outputs->filter_ctx = buffersrc_ctx;
    outputs->pad_idx    = 0;
    outputs->next       = NULL;

    /*
     * The buffer sink input must be connected to the output pad of
     * the last filter described by filters_descr; since the last
     * filter output label is not specified, it is set to "out" by
     * default.
     */
    inputs->name       = av_strdup("out");
    inputs->filter_ctx = buffersink_ctx;
    inputs->pad_idx    = 0;
    inputs->next       = NULL;


    if ((ret = avfilter_graph_parse_ptr(filter_graph, filters_descr,
                                        &inputs, &outputs, NULL)) < 0)
        goto end;

    if ((ret = avfilter_graph_config(filter_graph, NULL)) < 0)
        goto end;
    av_buffersink_set_frame_size(buffersink_ctx, enc_ctx->frame_size);
    *buffersrc_ctx_point=buffersrc_ctx;
    *buffersink_ctx_point=buffersink_ctx;

    /* Print summary of the sink buffer
     * Note: args buffer is reused to store channel layout string */
    outlink = buffersink_ctx->inputs[0];
    //av_get_channel_layout_string(args, sizeof(args), -1, outlink->channel_layout);
    av_log(NULL, AV_LOG_INFO, "Output: srate:%dHz fmt:%s chlayout:%s\n",
           (int)outlink->sample_rate,
           (char *)av_x_if_null(av_get_sample_fmt_name(outlink->format), "?"),
           args);

end:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);

    return ret;
}


/*int main(int argc, char **argv)
{






  
      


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
    bool if_hw=true;
    in_filename  = argv[1];
    subtitle_filename =argv[2];
    rtsp_path = argv[3];
     //printf("##################");
     //
       AVRational logo_tb = {0};
                    AVRational logo_fr = {0};
AVFrame *logo_frame = get_frame_from_jpeg_or_png_file2("/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png",&logo_tb,&logo_fr);
//AVFrame *logo_frame = get_frame_from_jpeg_or_png_file2("/home/laoflch/Documents/laoflch-mc-log22.png",&logo_tb,&logo_fr);
//
    TaskHandleProcessInfo *info=task_handle_process_info_alloc();
    info->video_codec_id=AV_CODEC_ID_HEVC;
    //info->height=1080;
    //info->width=1920;
    //info->bit_rate= 400000;
    //info->bit_rate= -1;
    //
    info->audio_channels=6;

    ret=push_video_to_rtsp_subtitle_logo(in_filename,atoi(argv[4]),atoi(argv[5]), subtitle_filename, &logo_frame,rtsp_path,if_hw,true,480,480*6,480*3,info);

    task_handle_process_info_free(info) ;
    return 0;
}*/

/* 初始化动态加载字幕流（内嵌字幕）时所需的 libass track */
av_cold int init_subtitles_dynamic( AssContext *ass, AVCodecContext *dec_ctx)
{
    int ret = 0;

    ass->track = ass_new_track(ass->library);
    if (!ass->track) {
        av_log(NULL, AV_LOG_ERROR, "Could not create a libass track\n");
        return AVERROR(EINVAL);
    }

    /* Initialize fonts */
    ass_set_fonts(ass->renderer, NULL, NULL, 1, NULL, 1);

    if (ass->force_style) {
        char **list = NULL;
        char *temp = NULL;
        char *ptr = av_strtok(ass->force_style, ",", &temp);
        int i = 0;
        while (ptr) {
            av_dynarray_add(&list, &i, ptr);
            if (!list) {
                ret = AVERROR(ENOMEM);
                goto end;
            }
            ptr = av_strtok(NULL, ",", &temp);
        }
        av_dynarray_add(&list, &i, NULL);
        if (!list) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        ass_set_style_overrides(ass->library, list);
        av_free(list);
    }

    /* Decode subtitles and push them into the renderer (libass) */
    if (dec_ctx && dec_ctx->subtitle_header)
        ass_process_codec_private(ass->track,
                                  dec_ctx->subtitle_header,
                                  dec_ctx->subtitle_header_size);
 end:
    return ret;
}

/* 字幕解码：位图字幕(PGS/DVD)转 YUVA420P，文本字幕(ASS/SRT)送入 libass */
int simple_subtitle_codec_func(AVPacket *pkt,SubtitleFrame *subtitle_frame,AVCodecContext *sub_condec_ctx,AVFormatContext *fmt_ctx,int *stream_mapping,InputStream **input_streams,OutputStream **output_streams,AssContext *ass){
    AVSubtitle subtitle;
    int got_frame = 0;
    int ret;

    if (!pkt || !subtitle_frame || !sub_condec_ctx)
        return 1;

    memset(&subtitle, 0, sizeof(subtitle));
    ret = avcodec_decode_subtitle2(sub_condec_ctx, &subtitle, &got_frame, pkt);
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "Error decoding subtitle: %d\n", ret);
        av_packet_unref(pkt);
        return 1;
    }

    if (got_frame <= 0) {
        avsubtitle_free(&subtitle);
        av_packet_unref(pkt);
        return 0;
    }

    if (subtitle.format == 0) {
        if (subtitle.num_rects > 0) {
            for (size_t i = 0; i < subtitle.num_rects; i++) {
                AVSubtitleRect *sub_rect = subtitle.rects[i];
                struct SwsContext *sws_ctx;

                if (!sub_rect)
                    continue;

                if (subtitle_frame->sub_frame == NULL)
                    subtitle_frame->sub_frame = av_frame_alloc();
                else
                    av_frame_unref(subtitle_frame->sub_frame);

                if (!subtitle_frame->sub_frame)
                    continue;

                subtitle_frame->sub_frame->width  = sub_rect->w;
                subtitle_frame->sub_frame->height = sub_rect->h;
                subtitle_frame->sub_frame->format = AV_PIX_FMT_YUVA420P;

                ret = av_frame_get_buffer(subtitle_frame->sub_frame, 0);
                if (ret < 0) {
                    av_log(NULL, AV_LOG_ERROR, "Could not allocate subtitle frame: %d\n", ret);
                    continue;
                }

                sws_ctx = sws_getContext(sub_rect->w, sub_rect->h, AV_PIX_FMT_PAL8,
                                         sub_rect->w, sub_rect->h, AV_PIX_FMT_YUVA420P,
                                         SWS_BILINEAR, NULL, NULL, NULL);
                if (sws_ctx) {
                    sws_scale(sws_ctx, (const uint8_t * const *)sub_rect->data, sub_rect->linesize,
                              0, sub_rect->h, subtitle_frame->sub_frame->data,
                              subtitle_frame->sub_frame->linesize);
                    sws_freeContext(sws_ctx);
                }

                subtitle_frame->pts = subtitle.pts;
                subtitle_frame->duration = subtitle.end_display_time - subtitle.start_display_time;
                subtitle_frame->is_display = 1;
            }
        } else {
            subtitle_frame->pts = subtitle.pts;
            subtitle_frame->duration = subtitle.end_display_time - subtitle.start_display_time;
            if (subtitle_frame->sub_frame)
                av_frame_unref(subtitle_frame->sub_frame);
            subtitle_frame->is_display = 0;
        }
    } else if (subtitle.format == 1) {
        int64_t start_time, duration;

        if (subtitle.pts <= 0 || subtitle.end_display_time == 0) {
            start_time = av_rescale_q(pkt->pts, fmt_ctx->streams[pkt->stream_index]->time_base, av_make_q(1, 1000));
            duration   = av_rescale_q(pkt->duration, fmt_ctx->streams[pkt->stream_index]->time_base, av_make_q(1, 1000));
        } else {
            start_time = av_rescale_q(subtitle.pts, AV_TIME_BASE_Q, av_make_q(1, 1000));
            duration   = subtitle.end_display_time;
        }

        for (size_t i = 0; i < subtitle.num_rects; i++) {
            char *ass_line = subtitle.rects[i]->ass;
            if (!ass_line)
                break;
            ass_process_chunk(ass->track, ass_line, strlen(ass_line), start_time, duration);
        }
    }

    avsubtitle_free(&subtitle);
    av_packet_unref(pkt);
    return 0;
}


