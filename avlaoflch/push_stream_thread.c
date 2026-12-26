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

/* 动态文本字幕（ASS / SubRip 等）的 libass 上下文。
 * 必须在主循环开始前初始化：部分片源（例如 SubRip 轨）的第一条字幕包
 * 可能早于第一帧视频到达，若等到视频滤镜初始化时才创建 AssContext，
 * simple_subtitle_codec_func 会拿到 NULL 指针并崩溃。 */
static void init_dynamic_subtitle_ass(FilterGraph *filter_graph_des, int width, int height)
{
    if (!filter_graph_des || filter_graph_des->ass != NULL)
        return;
    if (filter_graph_des->subtitle_stream_index < 0 || filter_graph_des->sub_frame)
        return;
    if (!filter_graph_des->subtitle_path || strcmp(filter_graph_des->subtitle_path, "") != 0)
        return;
    if (!filter_graph_des->subtitle_dec_ctx || width <= 0 || height <= 0)
        return;

    AssContext *ass = (AssContext *)av_mallocz(sizeof(*ass));
    if (!ass)
        return;

    ass->filename = filter_graph_des->subtitle_path;
    ass->stream_index = -1;
    ass->charenc = filter_graph_des->subtitle_charenc;
    ass->force_style = NULL;
    ass->fontsdir = NULL;
    ass->original_w = 0;
    ass->alpha = 0;
    ass->renderer = NULL;

    if (init(ass) < 0) {
        av_free(ass);
        return;
    }

    filter_graph_des->ass = ass;
    config_input(ass, AV_PIX_FMT_RGBA, width, height);
    init_subtitles_dynamic(ass, filter_graph_des->subtitle_dec_ctx);
    av_log(NULL, AV_LOG_INFO, "dynamic subtitle ass ready: stream=%d size=%dx%d\n",
           filter_graph_des->subtitle_stream_index, width, height);
}

/* 释放一个由本文件新建的 AssContext（不动 filename/charenc 字符串所有权）。 */
static void hs_free_ass_context(AssContext *ass)
{
    if (!ass)
        return;
    if (ass->track)
        ass_free_track(ass->track);
    if (ass->renderer)
        ass_renderer_done(ass->renderer);
    if (ass->library)
        ass_library_done(ass->library);
    av_free(ass);
}

static AssContext *hs_create_dynamic_ass(AVCodecContext *dec_ctx, const char *charenc,
                                         int width, int height)
{
    if (!dec_ctx || width <= 0 || height <= 0)
        return NULL;
    AssContext *ass = (AssContext *)av_mallocz(sizeof(*ass));
    if (!ass)
        return NULL;
    ass->filename = av_strdup("");
    ass->stream_index = -1;
    ass->charenc = av_strdup(charenc && charenc[0] ? charenc : "UTF-8");
    if (!ass->filename || !ass->charenc) {
        av_free(ass->filename);
        av_free(ass->charenc);
        av_free(ass);
        return NULL;
    }
    if (init(ass) < 0) {
        av_free(ass->filename);
        av_free(ass->charenc);
        av_free(ass);
        return NULL;
    }
    config_input(ass, AV_PIX_FMT_RGBA, width, height);
    if (init_subtitles_dynamic(ass, dec_ctx) < 0) {
        hs_free_ass_context(ass);
        av_free(ass->filename);
        av_free(ass->charenc);
        return NULL;
    }
    return ass;
}

static AssContext *hs_create_external_ass(const char *path, const char *charenc,
                                          int width, int height)
{
    if (!path || !path[0] || width <= 0 || height <= 0)
        return NULL;
    AssContext *ass = (AssContext *)av_mallocz(sizeof(*ass));
    if (!ass)
        return NULL;
    ass->filename = av_strdup(path);
    ass->stream_index = -1;
    ass->charenc = av_strdup(charenc && charenc[0] ? charenc : "UTF-8");
    if (!ass->filename || !ass->charenc) {
        av_free(ass->filename);
        av_free(ass->charenc);
        av_free(ass);
        return NULL;
    }
    if (init(ass) < 0) {
        av_free(ass->filename);
        av_free(ass->charenc);
        av_free(ass);
        return NULL;
    }
    config_input(ass, AV_PIX_FMT_RGBA, width, height);
    size_t plen = strlen(path);
    int is_ass = (plen >= 4 && strcasecmp(path + plen - 4, ".ass") == 0);
    int ret = is_ass ? init_ass(ass) : init_subtitles(ass);
    if (ret < 0) {
        hs_free_ass_context(ass);
        av_free(ass->filename);
        av_free(ass->charenc);
        return NULL;
    }
    return ass;
}

static void hs_free_subtitle_input_stream(InputStream *ist)
{
    if (!ist)
        return;
    if (ist->dec_ctx) {
        avcodec_free_context(&ist->dec_ctx);
    }
    if (ist->decoded_frame)
        av_frame_free(&ist->decoded_frame);
    if (ist->filter_frame)
        av_frame_free(&ist->filter_frame);
    if (ist->decoder_opts)
        av_dict_free(&ist->decoder_opts);
    av_free(ist);
}

/*
 * 原地切换字幕（保持视频解码/滤镜/编码器和 RTSP 输出会话不变）。
 * target_index >= 0: 切到内嵌字幕流（文本走 libass 动态 ASS，PGS 走位图队列）；
 * ext_path 非空: 切到外挂字幕文件（ASS 或 SRT 等）；
 * 两者都为空且 target_index < 0: 关闭字幕。
 * 返回 0 成功；<0 失败（调用方应回退整代重建）。
 */
static int hs_try_inplace_subtitle_switch(AVFormatContext *ifmt_ctx,
                                          InputStream **input_streams,
                                          int nb_input_streams,
                                          int *stream_mapping,
                                          int stream_mapping_size,
                                          enum AVHWDeviceType hw_type,
                                          AVBufferRef **hw_device_ctx,
                                          FilterGraph *fg,
                                          SubtitleFrame **sub_frame_io,
                                          int target_index,
                                          const char *ext_path,
                                          const char *charenc,
                                          int enc_w,
                                          int enc_h)
{
    if (!ifmt_ctx || !input_streams || !stream_mapping || !fg || !sub_frame_io)
        return -1;
    if (enc_w <= 0 || enc_h <= 0)
        return -2;
    if (!ext_path)
        ext_path = "";
    if (!charenc)
        charenc = "";

    /* 定位当前字幕槽位；没有则找一个空闲槽位 */
    int old_slot = -1;
    for (int si = 0; si < stream_mapping_size; si++) {
        int slot = stream_mapping[si];
        if (slot >= 0 && slot < nb_input_streams && input_streams[slot] &&
            input_streams[slot]->st &&
            input_streams[slot]->st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            old_slot = slot;
            break;
        }
    }
    int slot = old_slot;
    if (slot < 0) {
        for (int i = 0; i < nb_input_streams; i++) {
            if (!input_streams[i]) {
                slot = i;
                break;
            }
        }
    }

    bool need_embedded = (ext_path[0] == '\0' && target_index >= 0);
    if (need_embedded) {
        if (target_index >= ifmt_ctx->nb_streams || target_index >= stream_mapping_size)
            return -3;
        AVStream *st = ifmt_ctx->streams[target_index];
        if (!st || !st->codecpar || st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            return -4;
        if (slot < 0)
            return -5;
    }

    /* 准备新解码器（内嵌字幕） */
    InputStream *new_ist = NULL;
    if (need_embedded) {
        InputStream *tmp_arr[1] = {0};
        add_input_stream_cuda(ifmt_ctx, target_index, 0, false, hw_type,
                              hw_device_ctx, tmp_arr);
        new_ist = tmp_arr[0];
        if (!new_ist || !new_ist->dec_ctx) {
            hs_free_subtitle_input_stream(new_ist);
            return -6;
        }
    }

    /* 准备新渲染上下文（在锁外构建，失败时不影响当前播放） */
    AssContext *new_ass = NULL;
    SubtitleFrame *new_sf = NULL;
    if (ext_path[0] != '\0') {
        new_ass = hs_create_external_ass(ext_path, charenc, enc_w, enc_h);
        if (!new_ass) {
            hs_free_subtitle_input_stream(new_ist);
            return -7;
        }
    } else if (need_embedded) {
        const AVCodecDescriptor *desc =
            avcodec_descriptor_get(ifmt_ctx->streams[target_index]->codecpar->codec_id);
        if (desc && (desc->props & AV_CODEC_PROP_BITMAP_SUB)) {
            new_sf = alloc_subtitle_frame();
            if (!new_sf) {
                hs_free_subtitle_input_stream(new_ist);
                return -8;
            }
        } else {
            new_ass = hs_create_dynamic_ass(new_ist->dec_ctx, charenc, enc_w, enc_h);
            if (!new_ass) {
                hs_free_subtitle_input_stream(new_ist);
                return -9;
            }
        }
    }

    AssContext *old_ass = NULL;
    SubtitleFrame *old_sf = NULL;
    InputStream *old_ist = NULL;

    if (fg->sub_lock_init)
        pthread_mutex_lock(&fg->sub_lock);

    /* 清除所有旧字幕流映射 */
    for (int si = 0; si < stream_mapping_size; si++) {
        if (si >= ifmt_ctx->nb_streams ||
            ifmt_ctx->streams[si]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            stream_mapping[si] = -1;
    }
    if (need_embedded) {
        if (old_slot >= 0)
            old_ist = input_streams[old_slot];
        input_streams[slot] = new_ist;
        stream_mapping[target_index] = slot;
        new_ist = NULL; /* 所有权已交给 input_streams */
    } else if (old_slot >= 0) {
        old_ist = input_streams[old_slot];
        input_streams[old_slot] = NULL;
    }

    old_ass = fg->ass;
    old_sf = fg->sub_frame;
    /* 字幕 buffer 源当前指针若指向旧 PGS 的 display_frame，必须先脱钩回空白帧，
     * 否则 free_subtitle_frame(old_sf) 释放 display_frame 后，视频线程下一帧仍会
     * 对悬空指针调用 av_frame_free（堆损坏/double free）。若指向旧 ASS 自行分配的帧，
     * 则在这里一并释放，避免泄漏。 */
    if (fg->subtitle_frame && fg->subtitle_empty_frame) {
        AVFrame *cur_sub = *fg->subtitle_frame;
        AVFrame *empty_sub = *fg->subtitle_empty_frame;
        if (cur_sub && cur_sub != empty_sub) {
            if (!(old_sf && cur_sub == old_sf->display_frame))
                av_frame_free(fg->subtitle_frame);
        }
        *fg->subtitle_frame = empty_sub;
    }
    fg->ass = new_ass;
    fg->sub_frame = new_sf;
    fg->subtitle_dec_ctx = need_embedded ? input_streams[slot]->dec_ctx : NULL;
    fg->subtitle_stream_index = need_embedded ? target_index : -1;
    if (sub_frame_io)
        *sub_frame_io = new_sf;

    if (fg->sub_lock_init)
        pthread_mutex_unlock(&fg->sub_lock);

    if (old_ass)
        hs_free_ass_context(old_ass);
    if (old_sf)
        free_subtitle_frame(old_sf);
    if (old_ist)
        hs_free_subtitle_input_stream(old_ist);
    if (new_ist)
        hs_free_subtitle_input_stream(new_ist);

    av_log(NULL, AV_LOG_INFO,
           "hot_switch: in-place subtitle switch ok target=%d ext='%s' slot=%d\n",
           target_index, ext_path, slot);
    return 0;
}


OutputStream *add_output_stream_cup(AVFormatContext *oc,  int output_stream_index,bool hw,int codec_type,enum AVCodecID codec_id,OutputStream **output_streams )
{

  if(codec_type==AVMEDIA_TYPE_SUBTITLE){
    return NULL;
  };
  OutputStream *ost;
  //AVStream *st = avformat_new_stream(oc, NULL);
  AVStream *st = oc->streams[output_stream_index];

  AVCodecParameters *par = st->codecpar;

  int idx      = oc->nb_streams - 1, ret = 0;
  const char *bsfs = NULL, *time_base = NULL;
  char *next, *codec_tag = NULL;
  double qscale = -1;
  //int i;



  //GROW_ARRAY(output_streams, nb_output_streams);
  if (!(ost = av_mallocz(sizeof(*ost))))
    return NULL;

  output_streams[output_stream_index] = ost;

  //ost->file_index = nb_output_files - 1;
  ost->index      = idx;
  ost->st         = st;
  ost->forced_kf_ref_pts = AV_NOPTS_VALUE;

  ost->audio_fifo=NULL;
  ost->current_dts=-1;

  ost->min_pts_dts=0;

  //if(codec_type== AVMEDIA_TYPE_AUDIO&&if_audio_fifo){
  //ost->audio_fifo=av_mallocz(sizeof(AVAudioFifo *));
  //};
  //oc->streams[1]->codecpar-> 
  //st->codecpar->codec_type = codec_type;
  //printf("encodec_id:%d",codec_id);
  //
  if (codec_type== AVMEDIA_TYPE_VIDEO){

    if(hw){

      printf("codec_id:%d hevc:%d h264:%d \n",codec_id,AV_CODEC_ID_HEVC,AV_CODEC_ID_H264);
      switch(codec_id){
        case AV_CODEC_ID_HEVC:

          ost->enc = avcodec_find_encoder_by_name("hevc_nvenc");
          /* 驱动/GPU 不支持 NVENC 时回退到软编，避免任务直接失败 */
          if (!ost->enc)
            ost->enc = avcodec_find_encoder_by_name("libx265");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder(AV_CODEC_ID_HEVC);
          break;
        case AV_CODEC_ID_H264:

          ost->enc = avcodec_find_encoder_by_name("h264_nvenc");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder_by_name("libx264");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder(AV_CODEC_ID_H264);
          break;

        default:
          ost->enc = avcodec_find_encoder(codec_id);

      }
    }else{
      printf(" 2 codec_id:%d hevc:%d h264:%d \n",codec_id,AV_CODEC_ID_HEVC,AV_CODEC_ID_H264);
      switch(codec_id){
        case AV_CODEC_ID_H264:
          //
          ost->enc = avcodec_find_encoder_by_name("libx264");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder(AV_CODEC_ID_H264);
          break;
        case AV_CODEC_ID_HEVC:
          /* CPU 分支显式用 libx265：avcodec_find_encoder(HEVC) 取到哪个实现不保证 */
          ost->enc = avcodec_find_encoder_by_name("libx265");
          if (!ost->enc)
            ost->enc = avcodec_find_encoder(AV_CODEC_ID_HEVC);
          break;

        default:
          ost->enc = avcodec_find_encoder(codec_id);

      }

    }



    // ost->enc = avcodec_find_encoder_by_name("hevc_nvenc");
    //ost->enc_ctx->thread_count=6;
    //av_log(ost->enc_ctx, AV_LOG_INFO, "codec capabilities:%d",ost->enc_ctx->codec->capabilities);
    //ost->enc_ctx->active_thread_type=FF_THREAD_SLICE;
  }else if (codec_type== AVMEDIA_TYPE_AUDIO){
    switch(codec_id){
      case AV_CODEC_ID_AAC:
        /* 固定使用 FFmpeg 原生 aac 编码器。
         * 之前优先 libfdk_aac，而本管线给 fdk 开了 latm=1，且 7.1 声道下
         * 输出与 lal/HTTP-TS 的 AAC 配置不兼容，表现为 mpv 报
         * "unspecified sample rate / 0 channels / Error decoding audio"。 */
        ost->enc = avcodec_find_encoder_by_name("aac");
        if (!ost->enc)
          ost->enc = avcodec_find_encoder(codec_id);
        break;


      default:
        ost->enc = avcodec_find_encoder(codec_id);

    }


  }else{
    //printf("audio codec_id:%d  \n",codec_id);
    ost->enc = avcodec_find_encoder(codec_id);
  }
  if (!ost->enc) {
    fprintf(stderr, "Could not allocate video encodec \n");
    return NULL; 
  }




  ost->enc_ctx = avcodec_alloc_context3(ost->enc);


  if (!ost->enc_ctx) {
    fprintf(stderr, "Could not allocate video encodec context\n");
    return NULL; 
  }

  //printf("sample_fmt:%d par sample_fmt:%d bit rate:%d \n",ost->enc_ctx->sample_fmt,par->format,par->bit_rate);

  //printf("audio stream time  sample_rate:%d channel_layout:%d channels:%d\n",par->sample_rate,par->channel_layout,par->channels);
  ret = avcodec_parameters_to_context(ost->enc_ctx, par);
  if (ret < 0){
    printf("error code %d \n",ret);
    return NULL;
  }
  //printf("sample_fmt:%d par sample_fmt:%d\n",ost->enc_ctx->sample_fmt,par->format);
  if (codec_type== AVMEDIA_TYPE_VIDEO||codec_type== AVMEDIA_TYPE_AUDIO){
    //    ost->enc = avcodec_find_encoder_by_name("h264_nvenc");
    ost->enc_ctx->thread_count=8;

    //线程数可以设置成core数的两倍,提升线程并发度才能保证高质量的音频转换速度，降低音频编码延迟
    //ost->enc_ctx->
    //av_log(ost->enc_ctx, AV_LOG_INFO, "codec capabilities:%d",ost->enc_ctx->codec->capabilities);
    ost->enc_ctx->thread_type=FF_THREAD_FRAME;
    //if(!av_dict_get(ost->encoder_opts,"threads",NULL,0))
    av_dict_set(&(ost->encoder_opts),"threads","8",0);
  }
  printf("**********************************88 %d \n",ost->enc_ctx);

  return ost;
}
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

/* 热切换续播：向指定方向 seek 后读出首个视频包，返回其实际时间戳（微秒）。
 * Matroska 等容器的公开索引可能尚未解析完整，直接探测一次更可靠。 */
static int hs_probe_video_keyframe_ts(AVFormatContext *ic, int video_index,
                                      int64_t target_us, int backward, int64_t *out_us)
{
  if (!ic || !out_us || video_index < 0 || video_index >= (int)ic->nb_streams)
    return AVERROR(EINVAL);
  int ret;
  if (backward)
    ret = avformat_seek_file(ic, -1, INT64_MIN, target_us, target_us, 0);
  else
    ret = avformat_seek_file(ic, -1, target_us, target_us, INT64_MAX, 0);
  if (ret < 0)
    return ret;
  AVPacket *tmp = av_packet_alloc();
  if (!tmp)
    return AVERROR(ENOMEM);
  *out_us = AV_NOPTS_VALUE;
  for (int tries = 0; tries < 200; tries++) {
    ret = av_read_frame(ic, tmp);
    if (ret < 0)
      break;
    if (tmp->stream_index == video_index) {
      int64_t pts = tmp->pts != AV_NOPTS_VALUE ? tmp->pts : tmp->dts;
      if (pts != AV_NOPTS_VALUE) {
        *out_us = av_rescale_q(pts, ic->streams[video_index]->time_base, AV_TIME_BASE_Q);
        av_packet_unref(tmp);
        ret = 0;
        break;
      }
    }
    av_packet_unref(tmp);
  }
  av_packet_free(&tmp);
  if (*out_us == AV_NOPTS_VALUE)
    return ret < 0 ? ret : AVERROR_STREAM_NOT_FOUND;
  return 0;
}


/* 热切换：音频原地切换。
 * 视频/字幕/Logo 滤镜、输出封装和 RTSP 连接全部保持不变，只暂停音频工作线程，
 * 替换音频输入解码器与音频滤镜图，再把后续该音轨的包映射到原音频输出槽。
 * 要求目标音轨为音频、当前代已有音频输出且采样率/声道数一致；否则返回负值由监督线程
 * 回退到整代软重建。成功后 RTSP 会话不断开、视频帧不中断。 */
static int hs_try_inplace_audio_switch(AVFormatContext *ifmt_ctx,
                                       InputStream **input_streams,
                                       int nb_input_streams,
                                       OutputStream **output_streams,
                                       int nb_output_streams,
                                       int *stream_mapping,
                                       int stream_mapping_size,
                                       bool if_hw,
                                       enum AVHWDeviceType hw_type,
                                       AVBufferRef **hw_device_ctx,
                                       int target_index,
                                       AVThreadMessageQueue **audio_pkt_queue,
                                       pthread_t *aid,
                                       bool *has_start_audio_handle,
                                       HandleAudioThreadArg **arg_ptr,
                                       AVFilterGraph **afilter_graph,
                                       AVFilterContext **abuffersrc_ctx,
                                       AVFilterContext **abuffersink_ctx)
{
  if (!ifmt_ctx || !input_streams || !output_streams || !stream_mapping ||
      !audio_pkt_queue || !aid || !has_start_audio_handle || !arg_ptr)
    return -1;
  if (!*has_start_audio_handle || !*arg_ptr || !(*arg_ptr)->dec_ctx)
    return -2;
  if (target_index < 0 || target_index >= stream_mapping_size)
    return -3;

  int a_slot = -1;
  for (int oi = 0; oi < nb_output_streams; oi++) {
    if (output_streams[oi] && output_streams[oi]->enc_ctx &&
        output_streams[oi]->enc_ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
      a_slot = oi;
      break;
    }
  }
  if (a_slot < 0 || a_slot >= nb_input_streams)
    return -4;

  int old_in = -1;
  for (int i = 0; i < stream_mapping_size; i++) {
    if (stream_mapping[i] == a_slot &&
        ifmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
      old_in = i;
      break;
    }
  }
  if (old_in < 0 || old_in == target_index)
    return -5;
  if (stream_mapping[target_index] >= 0)
    return -6; /* 目标流已被视频/字幕等占用 */

  AVStream *nst = ifmt_ctx->streams[target_index];
  if (!nst || nst->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
    return -7;
  AVCodecContext *enc = output_streams[a_slot]->enc_ctx;
  if (!enc || nst->codecpar->sample_rate != enc->sample_rate)
    return -8;
  if (nst->codecpar->channels > 0 && enc->channels > 0 &&
      nst->codecpar->channels != enc->channels)
    return -9;
  if (!avcodec_find_decoder(nst->codecpar->codec_id))
    return -10;

  /* 先停音频工作线程；err_recv=EOF 会放完队列再退出 */
  if (*audio_pkt_queue)
    av_thread_message_queue_set_err_recv(*audio_pkt_queue, AVERROR_EOF);
  if (pthread_join(*aid, NULL) != 0)
    return -11;
  *has_start_audio_handle = false;
  if (*audio_pkt_queue)
    av_thread_message_queue_set_err_recv(*audio_pkt_queue, 0);

  if (afilter_graph && *afilter_graph) {
    avfilter_graph_free(afilter_graph);
  }
  if (abuffersrc_ctx) *abuffersrc_ctx = NULL;
  if (abuffersink_ctx) *abuffersink_ctx = NULL;

  InputStream *old_ist = input_streams[a_slot];
  if (old_ist) {
    if (old_ist->dec_ctx)
      avcodec_free_context(&old_ist->dec_ctx);
    av_freep(&old_ist);
    input_streams[a_slot] = NULL;
  }

  add_input_stream_cuda(ifmt_ctx, target_index, a_slot, if_hw, hw_type,
                        hw_device_ctx, input_streams);
  InputStream *nist = input_streams[a_slot];
  if (!nist || !nist->dec_ctx)
    return -12;
  /* 新音轨从当前包重新建立控速基准，不影响视频既有基准 */
  nist->rate_anchored = false;
  nist->dts = 0;
  nist->pts = 0;

  stream_mapping[old_in] = -1;
  stream_mapping[target_index] = a_slot;

  HandleAudioThreadArg *arg = *arg_ptr;
  arg->dec_ctx = nist->dec_ctx;
  arg->enc_ctx = &output_streams[a_slot]->enc_ctx;
  arg->out_stream_index = a_slot;
  arg->stream_mapping = stream_mapping;
  arg->input_streams = input_streams;
  arg->output_streams = output_streams;
  arg->filter_graph = afilter_graph;
  arg->buffersrc_ctx = abuffersrc_ctx;
  arg->buffersink_ctx = abuffersink_ctx;
  arg->audio_pkt_queue = audio_pkt_queue;

  if (pthread_create(aid, NULL, filter_audio_codec_thread_func, arg) != 0)
    return -13;
  *has_start_audio_handle = true;
  av_log(NULL, AV_LOG_INFO,
         "hot_switch: in-place audio switch old=%d new=%d (rtsp kept alive)\n",
         old_in, target_index);
  return 0;
}

int push2rtsp_sub_logo_thread(const char *video_file_path, const int video_index, const int audio_index,const int subtitle_index,const char *subtitle_file_path,AVFrame **logo_frame,const char *rtsp_push_path,bool if_hw,bool if_logo_fade,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames,TaskHandleProcessInfo *task_handle_process_info){
  printf("&&&&&&&&&&&&&&&&&&&&&&&&&&\n");
  /*函数内全局输入输出流数组&流数目
  */
  InputStream **input_streams = NULL;
  int        nb_input_streams = 0;
  OutputStream **output_streams = NULL;
  int        nb_output_streams = 0;

  AVOutputFormat *ofmt = NULL;

  SubtitleFrame *sub_frame=NULL;
  



  /*初始化输入ForamtContext
  */
  AVFormatContext *ifmt_ctx = avformat_alloc_context(), *ofmt_ctx = NULL;
  AVBufferRef **hw_device_ctx;// =(AVBufferRef **)av_malloc(sizeof(AVBufferRef **));


  /*初始化pkt,out_pkt,frame*/
  AVPacket *pkt=av_packet_alloc();
  AVPacket *out_pkt=av_packet_alloc();
  AVFrame *frame=av_frame_alloc();


  /*初始化视频滤镜*/

  AVFilterGraph **filter_graph= (AVFilterGraph **)av_malloc(sizeof(AVFilterGraph *));
  *filter_graph=NULL;
  //主源
  AVFilterContext **mainsrc_ctx=(AVFilterContext **)av_malloc(sizeof(AVFilterContext **));
  //logo源 
  AVFilterContext **logo_ctx=(AVFilterContext **)av_malloc(sizeof(AVFilterContext **));
  AVFilterContext **subtitle_ctx=(AVFilterContext **)av_malloc(sizeof(AVFilterContext **));

  AVFilterContext **resultsink_ctx = (AVFilterContext **)av_malloc(sizeof(AVFilterContext **));

  /*初始化滤镜描述*/
  FilterGraph *filter_graph_des = av_mallocz(sizeof(*filter_graph_des));
  pthread_mutex_init(&filter_graph_des->sub_lock, NULL);
  filter_graph_des->sub_lock_init = 1;
  filter_graph_des->subtitle_path=av_mallocz(strlen(subtitle_file_path)+1);

  filter_graph_des->current_frame_pts=0;
  filter_graph_des->ass=NULL;
  filter_graph_des->overlay_ctx=NULL;

  //filter_graph_des->packet_queue=av_fifo_alloc(sizeof(PacketDes)*10);
  //filter_graph_des->encode_delay=-1;
  //filter_graph_des->encode_start=-1;


  //printf("###############f %s \n",filter_graph_des->subtitle_path);

  /*复制字幕文件名*/
  strcpy(filter_graph_des->subtitle_path, subtitle_file_path);


  /*初始化指向音频滤镜指针的指针*/
  AVFilterGraph **afilter_graph= (AVFilterGraph **)av_malloc(sizeof(AVFilterGraph **));
  *afilter_graph=NULL;

  /*初始化指向音频滤镜src指针的指针*/
  AVFilterContext **abuffersrc_ctx=(AVFilterContext **)av_malloc(sizeof(AVFilterContext **));
  *abuffersrc_ctx=NULL;
  /*初始化指向音频滤镜sink指针的指针*/
  AVFilterContext **abuffersink_ctx = (AVFilterContext **)av_malloc(sizeof(AVFilterContext **));
  *abuffersink_ctx=NULL;

  /*音频滤镜定义语句*/
  char *afilters_descr=NULL;
  char afilters_descr_buf[256] = {0};
  /*初始化logo帧*/
  AVFrame *new_logo_frame=av_frame_alloc();
  //AVFrame *new_logo_frame=(*logo_frame);
  new_logo_frame->width=(*logo_frame)->width;
  new_logo_frame->height=(*logo_frame)->height;
  new_logo_frame->format=(*logo_frame)->format;


  int ret;
  bool output_header_written = false;
  /*初始化logo帧的buffer空间*/
  ret=av_frame_get_buffer(new_logo_frame, 1) ;
  if (ret<0){
    printf("Error: fill new logo frame failed:%d \n",ret);

  }

  (*logo_frame)->hw_frames_ctx=NULL;
  //printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@12564 %d \n", (*logo_frame)->data[0]);
  /*拷贝输入logo帧到新的logo帧,避免输入logo帧被外部调用程序释放,如：golang*/      
  ret=av_frame_copy_props(new_logo_frame, (*logo_frame));//拷贝属性
  //printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@12565 %d \n", (*logo_frame));
  ret=av_frame_copy(new_logo_frame, (*logo_frame));//拷贝数据
  //printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@12566 %d \n", (*logo_frame));
  if (ret<0){
    printf("Error: copy logo frame failed:%d \n",ret);

  }


  //AVFrame  *subtitle_empty_frame=NULL;g
  // if(!subtitle_empty_frame)en_empty_layout_frame(100,100);
  //
  filter_graph_des->subtitle_empty_frame=(AVFrame **)av_malloc(sizeof(AVFrame **));

  filter_graph_des->subtitle_frame=(AVFrame **)av_malloc(sizeof(AVFrame **));
  //memset(filter_graph_des->subtitle_frame,0,sizeof(AVFrame **));
  *(filter_graph_des->subtitle_frame)=NULL;
  gen_empty_layout_frame_yuva420p(filter_graph_des->subtitle_empty_frame,10,10);
  filter_graph_des->logo_frame=&new_logo_frame;
  //    filter_graph_des->subtitle_frame=filter_graph_des->subtitle_empty_frame;
  *(filter_graph_des->subtitle_frame)=*(filter_graph_des->subtitle_empty_frame);
  /*手动释放输入logo帧*/ 
  av_frame_unref(*logo_frame);
  av_frame_free(logo_frame);
  //logo_frame=NULL;

  filter_graph_des->if_hw=if_hw;
  filter_graph_des->if_fade=if_logo_fade;

  filter_graph_des->duration_frames=duration_frames;
  filter_graph_des->interval_frames = interval_frames;
  filter_graph_des->present_frames=present_frames;


  //filter_graph_des->sub_type=sub_type;
  filter_graph_des->subtitle_stream_index=subtitle_index;


  AVThreadMessageQueue **video_pkt_queue=av_mallocz(sizeof( AVThreadMessageQueue **));
  AVThreadMessageQueue **audio_pkt_queue=av_mallocz(sizeof( AVThreadMessageQueue **));
  /* 必须初始化：纯视频/纯音频输入时，对应的解码线程根本不会被创建，
   * 未初始化的 pthread_t 直接丢给 pthread_join 会 SIGSEGV。 */
  pthread_t vid = 0, aid = 0;

  bool has_start_video_handle=false;
  bool has_start_audio_handle=false;
  HandleAudioThreadArg *audio_thread_arg = NULL;

  //缓冲队列不宜过大，最好与帧率匹配 
  ret=av_thread_message_queue_alloc(video_pkt_queue, 120, sizeof(AVPacket **));

  if(ret<0){

    goto end;

  }else{

    //av_thread_message_queue_set_free_func(&video_pkt_queue, NULL);

  }
  ret=av_thread_message_queue_alloc(audio_pkt_queue, 120, sizeof(AVPacket **));
  if(ret<0){

    goto end;

  }else{

    //av_thread_message_queue_set_free_func(&video_pkt_queue, NULL);

  }

  int  i;
  int stream_index = 0;
  int *stream_mapping = NULL;
  int stream_mapping_size = 0;
  bool ifcodec=true;//是否解编码
  bool rate_emu = true;//是否按照播放速度推流
  int audio_pts=0;

  /*解码Context和编码Context
  */
  AVCodecContext *dec_ctx= NULL,*enc_ctx= NULL;
  enum AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;



  /*视频解编码处理函数
  */
  int (*handle_video_codec)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *,InputStream **input_streams,OutputStream **output_streams);  

  /*视频滤镜解编码处理函数
  */
  int (*handle_video_complex_filter)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,InputStream **,int *,OutputStream **),InputStream **,int *,AVFilterGraph **,AVFilterContext **,AVFilterContext **,AVFilterContext **,AVFilterContext **,FilterGraph *,OutputStream **output_streams );  



  /*音频解编码处理函数
   * */
  uint64_t (*handle_audio_codec)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *,uint64_t); 

  /*音频滤镜解编码处理函数
  */
  uint64_t (*handle_audio_complex_filter)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,InputStream **,int *,OutputStream **),InputStream **,int *,uint64_t,OutputStream **,AVFilterContext **, AVFilterContext **,AVFilterGraph **,char *afilter_desrc);

  /*字幕解编码处理函数
  */
  int (*handle_subtitle_codec)(AVPacket *pkt,SubtitleFrame *subtitle_frame,AVCodecContext *sub_condec_ctx,AVFormatContext *fmt_ctx,int *stream_mapping,InputStream **input_streams,OutputStream **output_streams,AssContext *ass);  


  /*帧输出处理函数
   * */
  int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,InputStream **,int *,OutputStream **);  



  /*设置日志级别
   * */


  av_log_set_level(getenv("PS_QUIET_LOG") ? AV_LOG_INFO : AV_LOG_DEBUG);


  /*设置帧处理函数
  */ 
  handle_video_codec=simple_video_codec_func;
  handle_interleaved_write_frame=interleaved_write_frame_thread_func;
  //if(if_hw){
  // handle_video_complex_filter=all_subtitle_logo_native_video_codec_thread_func;
  //}else{
  handle_video_complex_filter=all_subtitle_logo_native_video_codec_thread_func;

  //}
  //handle_video_complex_filter=only_dec_enc_native_cuda_video_codec_func; 
  //handle_audio_complex_filter=auto_audio_cuda_codec_func;
  handle_audio_complex_filter=filter_audio_cuda_codec_func;
  handle_subtitle_codec=simple_subtitle_codec_func;

  /*设置ifmt的callback处理函数
  */
  ifmt_ctx->interrupt_callback=int_cb;


  /*初始化硬件加速设备
  */ 
  if(if_hw){
    type = av_hwdevice_find_type_by_name("cuda");
    if (type == AV_HWDEVICE_TYPE_NONE) {
      av_log(NULL,AV_LOG_ERROR, "Device type %s is not supported.\n", "cuda");
      av_log(NULL,AV_LOG_ERROR, "Available device types:");
      while((type = av_hwdevice_iterate_types(type)) != AV_HWDEVICE_TYPE_NONE)
        av_log(NULL,AV_LOG_ERROR, " %s \n", av_hwdevice_get_type_name(type));
    }
  }




  /*打开视频文件
  */ 
  if ((ret = avformat_open_input(&ifmt_ctx, video_file_path, 0, 0)) < 0) {
    av_log(NULL,AV_LOG_ERROR, "Could not open input file '%s'", video_file_path);
    goto end;
  }

  /*查看视频流信息
  */ 
  if ((ret = avformat_find_stream_info(ifmt_ctx, 0)) < 0) {
    av_log(NULL,AV_LOG_ERROR,"Failed to retrieve input stream information");
    goto end;
  }

  /*打印视频流信息
  */ 
  av_dump_format(ifmt_ctx, 0, video_file_path, 0);

  /* 热切换续播：仅当控制块显式给了 resume_seek_ms（>0）时才 seek，
   * 普通任务该字段恒为 0，输入打开与读取流程与此前完全一致。 */
  if (task_handle_process_info && task_handle_process_info->control &&
      task_handle_process_info->control->resume_seek_ms > 0) {
    int64_t seek_ms = task_handle_process_info->control->resume_seek_ms;
    if (ifmt_ctx->duration > 0 && ifmt_ctx->duration != AV_NOPTS_VALUE &&
        seek_ms * 1000 > ifmt_ctx->duration - 500000) {
      seek_ms = ifmt_ctx->duration / 1000 - 500;
      if (seek_ms < 0) seek_ms = 0;
    }
    int64_t target = seek_ms * 1000; /* AV_TIME_BASE 单位（微秒） */
    /* 关键帧对齐续播：探测目标前后最近的关键帧，选跳转量更小的一侧。
     * 固定向后会在长 GOP 片源上倒退数秒（进度卡住并重播旧内容），固定向前又可能跳过一大段。
     * 先探测前一关键帧；若倒退超过 1s，再探测下一关键帧并取更近者。 */
    int seek_backward = 1;
    int64_t back_ts = AV_NOPTS_VALUE, fwd_ts = AV_NOPTS_VALUE;
    if (video_index >= 0 && video_index < (int)ifmt_ctx->nb_streams) {
      if (hs_probe_video_keyframe_ts(ifmt_ctx, video_index, target, 1, &back_ts) == 0 &&
          back_ts != AV_NOPTS_VALUE && target >= back_ts && target - back_ts > 1000000) {
        if (hs_probe_video_keyframe_ts(ifmt_ctx, video_index, target, 0, &fwd_ts) == 0 &&
            fwd_ts != AV_NOPTS_VALUE && fwd_ts >= target &&
            (fwd_ts - target) < (target - back_ts)) {
          seek_backward = 0;
        }
      } else if (back_ts == AV_NOPTS_VALUE) {
        if (hs_probe_video_keyframe_ts(ifmt_ctx, video_index, target, 0, &fwd_ts) == 0 &&
            fwd_ts != AV_NOPTS_VALUE && fwd_ts >= target)
          seek_backward = 0;
      }
    }
    if (seek_backward)
      ret = avformat_seek_file(ifmt_ctx, -1, INT64_MIN, target, target, 0);
    else
      ret = avformat_seek_file(ifmt_ctx, -1, target, target, INT64_MAX, 0);
    if (ret < 0)
      ret = av_seek_frame(ifmt_ctx, -1, target, seek_backward ? AVSEEK_FLAG_BACKWARD : 0);
    if (ret < 0)
      ret = avformat_seek_file(ifmt_ctx, -1, INT64_MIN, target, INT64_MAX, 0);
    if (ret < 0)
      av_log(NULL, AV_LOG_WARNING, "resume seek to %" PRId64 " ms failed: %d\n", seek_ms, ret);
    else
      av_log(NULL, AV_LOG_INFO, "resume seek to %" PRId64 " ms ok (%s keyframe, back=%" PRId64 " fwd=%" PRId64 ")\n",
             seek_ms, seek_backward ? "prev" : "next", back_ts, fwd_ts);
    avformat_flush(ifmt_ctx);
  }
  // ret=handle_seek(ifmt_ctx,task_handle_process_info->control );

  //task_handle_process_info->control->subtitle_time_offset+=task_handle_process_info->control->seek_time*1000;
  //task_handle_process_info->control->seek_time=0x00;
  //ret = av_read_frame(ifmt_ctx, pkt); 

  /*打开RTSP视频推流Context
  */ 
  /* 目标封装：rtmp:// 走 FLV，其余（rtsp://）保持 RTSP。
   * 原先写死 RTSP，导致 rtmp 地址也用 rtsp muxer，推流必然失败。 */
  const char *push_oformat = (strncmp(rtsp_push_path, "rtmp", 4) == 0) ? "flv" : "RTSP";
  avformat_alloc_output_context2(&ofmt_ctx, NULL, push_oformat, rtsp_push_path);

  /* RTMP 的封装是 FLV，flv muxer 只支持 H.264（写 HEVC 会直接 -ENOSYS）。
   * 目标为 rtmp:// 时把视频编码切到 H.264：CUDA 走 h264_nvenc，CPU 走 libx264。 */
  int force_h264_output = (strncmp(rtsp_push_path, "rtmp", 4) == 0);
  av_log(NULL, AV_LOG_INFO, "output format:%s force_h264:%d\n",
         ofmt_ctx->oformat->name, force_h264_output);
  if (!ofmt_ctx) {
    av_log(NULL,AV_LOG_ERROR,  "Could not create output context\n");
    ret = AVERROR_UNKNOWN;
    goto end;
  }


  /*设置RTSP视频推流协议为TCP
  */ 
  AVDictionary* options = NULL;

  av_dict_set(&options, "rtsp_transport", "tcp", 0);
  //av_dict_set(&options, "buffer_size", "838860000", 0);
  av_dict_set(&options, "buffer_size", "102400000", 0);
  av_dict_set(&options, "max_delay", "60000000", 0);

  av_dict_set(&options, "timeout","60000000",0);
  av_dict_set(&options, "stimeout","60000000",0);

  stream_mapping_size = ifmt_ctx->nb_streams;

  /*初始化stream_mapping 
  */
  stream_mapping = av_mallocz_array(stream_mapping_size, sizeof(*stream_mapping));
  if (!stream_mapping) {
    ret = AVERROR(ENOMEM);
    goto end;
  }

  ofmt = ofmt_ctx->oformat;


  int flv_video_out_count = 0;
  for (i = 0; i < ifmt_ctx->nb_streams; i++) {
    stream_mapping[i] = -1;

    //选择视频流,音频流和字幕流
    if (i!=video_index&&i!=audio_index
        &&i!=subtitle_index){
      //if(i!=video_index){
      continue;
    }
    //数组扩容
    GROW_ARRAY(input_streams, nb_input_streams);

    av_log(NULL,AV_LOG_DEBUG,"i: %d nb_input_streams %d \n",i,nb_input_streams);
    //增加输入流
    add_input_stream_cuda(ifmt_ctx,i,nb_input_streams-1,if_hw,type,hw_device_ctx,input_streams);


    AVStream *out_stream;
    AVStream *in_stream = ifmt_ctx->streams[i];

    //输入流解码参数
    AVCodecParameters *in_codecpar = in_stream->codecpar;
    stream_mapping[i]=nb_input_streams-1;
    //初始化字幕帧
    if(i==subtitle_index&&in_codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE){
      filter_graph_des->subtitle_dec_ctx=input_streams[nb_input_streams-1]->dec_ctx;
      AVCodecDescriptor *dec_desc = avcodec_descriptor_get(in_stream->codecpar->codec_id);
      if (dec_desc && (dec_desc->props & AV_CODEC_PROP_BITMAP_SUB)){

        sub_frame=alloc_subtitle_frame();
        sub_frame->pts=0;
        filter_graph_des->sub_frame=sub_frame;

      }
    }

    /* FLV 封装只允许一路视频；RTMP 时跳过额外视频流（例如 mkv 里的第二路 1080p / 封面图）。
     * 否则 flv muxer 会报 "at most one video stream is supported in flv" 并 -22。 */
    if (force_h264_output && in_codecpar->codec_type == AVMEDIA_TYPE_VIDEO && flv_video_out_count >= 1) {
      av_log(NULL, AV_LOG_WARNING, "skip extra video stream #%d for FLV/RTMP\n", i);
      stream_mapping[i] = -1;
      continue;
    }

    if(in_codecpar->codec_type == AVMEDIA_TYPE_AUDIO||in_codecpar->codec_type==AVMEDIA_TYPE_VIDEO){

      //新建ofmt_ctx的输出流
      out_stream = avformat_new_stream(ofmt_ctx, NULL);
      if (!out_stream) {
        av_log(NULL,AV_LOG_ERROR, "Failed allocating output stream\n");
        ret = AVERROR_UNKNOWN;
        goto end;
      }

      if (in_codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
        flv_video_out_count++;


      /*进入解编码处理
      */

      if(ifcodec){
        GROW_ARRAY(output_streams, nb_output_streams);
        OutputStream *output_stream;

        /*配置输出流,字幕流不配置输出流
        */
        if (in_codecpar->codec_type == AVMEDIA_TYPE_AUDIO){
          //音频,RTSP推流，音频只支持AAC
          output_stream = add_output_stream_cup(ofmt_ctx, nb_output_streams-1,if_hw, in_codecpar->codec_type,AV_CODEC_ID_AAC,output_streams);
        }else if (in_codecpar->codec_type == AVMEDIA_TYPE_VIDEO){

          //视频
          output_stream = add_output_stream_cup(ofmt_ctx, nb_output_streams-1,if_hw, in_codecpar->codec_type,(force_h264_output?AV_CODEC_ID_H264:task_handle_process_info->video_codec_id),output_streams);
          //printf("##################121-1 %d  \n",output_stream->enc_ctx);
        }


        if (!output_stream) {
          av_log(NULL,AV_LOG_ERROR, "Could not allocate output stream\n");
          ret = AVERROR_UNKNOWN;
          goto end;

        }

        printf("&&&&&&&&&&&&&&&&&&&&&&&&&&2 %d \n ",output_stream->enc_ctx);
        enc_ctx=output_stream->enc_ctx;

        /*设置enc_ctx的视频
        */
        if (in_codecpar->codec_type==AVMEDIA_TYPE_VIDEO){



          /*统计进度,已视频流为主
          */

          if (task_handle_process_info==NULL){

            TaskHandleProcessInfo *info=av_malloc(sizeof(TaskHandleProcessInfo *)); 

            task_handle_process_info=info  ; 
          }

          av_log(NULL,AV_LOG_DEBUG,"Total frames:%"PRId64"\n",ifmt_ctx->duration); 

          task_handle_process_info->total_duration=ifmt_ctx->duration;

          task_handle_process_info->pass_duration=0;

          //提取输入流的比特率
          if(task_handle_process_info->bit_rate==0){

            task_handle_process_info->bit_rate=ifmt_ctx->bit_rate;


            //enc_ctx->bit_rate=task_handle_process_info->bit_rate;
          }else if (task_handle_process_info->bit_rate>0){

            enc_ctx->bit_rate=task_handle_process_info->bit_rate;

          }

          //设置编码Context的编码器类型      
          enc_ctx->codec_type = AVMEDIA_TYPE_VIDEO;

          enc_ctx->sample_rate=input_streams[nb_input_streams-1]->dec_ctx->sample_rate;
          //设置编码Context的time_base 
          //enc_ctx->time_base = input_streams[nb_input_streams-1]->dec_ctx->time_base;
          //enc_ctx->time_base.den=24000;
          //enc_ctx->time_base.num=1001;   
          enc_ctx->time_base=av_inv_q(input_streams[nb_input_streams-1]->dec_ctx->framerate) ;  
          av_log(NULL,AV_LOG_INFO,"video stream time base:{%d %d} framerate:{%d %d} src_tb:{%d %d} bitrate :%d \n",enc_ctx->time_base.den,enc_ctx->time_base.num,input_streams[nb_input_streams-1]->dec_ctx->framerate.num,input_streams[nb_input_streams-1]->dec_ctx->framerate.den,input_streams[nb_input_streams-1]->dec_ctx->time_base.num,input_streams[nb_input_streams-1]->dec_ctx->time_base.den,enc_ctx->bit_rate);
          //设置编码Context的尺寸 

          if(task_handle_process_info->width>0&&task_handle_process_info->height>0){
            enc_ctx->width=task_handle_process_info->width;
            enc_ctx->height=task_handle_process_info->height; 


          }else{
            enc_ctx->width = input_streams[nb_input_streams-1]->dec_ctx->width;
            enc_ctx->height = input_streams[nb_input_streams-1]->dec_ctx->height;

          }

          /* 仅 CUDA 硬编需要 64 位高度对齐；CPU 软编保持源高度，
           * 否则 1080 会被裁成 1024。 */

          //enc_ctx->width=3840;
          //enc_ctx->height=1616;


          if(task_handle_process_info&&task_handle_process_info->encodec_para&&(task_handle_process_info->encodec_para->vq_min>0||task_handle_process_info->encodec_para->vq_max>0)){
            //enc_ctx->qmax=task_handle_process_info->encodec_para->vq_max;
            //if(0){
            av_log(NULL,AV_LOG_DEBUG,"set enc_ctx vq_min:%d vq_max:%d\n",task_handle_process_info->encodec_para->vq_min,task_handle_process_info->encodec_para->vq_max>0);
            enc_ctx->flags|=AV_CODEC_FLAG_QSCALE;
            enc_ctx->qmin=task_handle_process_info->encodec_para->vq_min;
            enc_ctx->qmax=task_handle_process_info->encodec_para->vq_max;

          }
          

          enc_ctx->sample_aspect_ratio = input_streams[nb_input_streams-1]->dec_ctx->sample_aspect_ratio;
          if(task_handle_process_info&&task_handle_process_info->encodec_para&&task_handle_process_info->encodec_para->v_gop_size){
            enc_ctx->gop_size=task_handle_process_info->encodec_para->v_gop_size;
          }

          if(task_handle_process_info&&task_handle_process_info->encodec_para&&task_handle_process_info->encodec_para->v_max_b_frames){
            enc_ctx->gop_size=task_handle_process_info->encodec_para->v_max_b_frames;
          }


          //init_filter_graph_func(pkt,out_pkt,frame,input_streams[stream_mapping[pkt->stream_index]]->dec_ctx,&output_streams[stream_mapping[pkt->stream_index]]->enc_ctx,ifmt_ctx,ofmt_ctx,stream_mapping[pkt->stream_index],handle_interleaved_write_frame,input_streams,stream_mapping,filter_graph,mainsrc_ctx,logo_ctx,resultsink_ctx,filter_graph_des, output_streams);

          //printf("!!!!!!!!!!!!!!!!!!!!!11 %d \n",input_streams[nb_input_streams-1]->dec_ctx->hw_);
          if(if_hw){
            //硬件加速    
            enc_ctx->pix_fmt=AV_PIX_FMT_CUDA;
            //enc_ctx->sw_pix_fmt=AV_PIX_FMT_P010LE;
            enc_ctx->sw_pix_fmt=AV_PIX_FMT_YUV420P;

            /* set hw_frames_ctx for encoder's AVCodecContext 
             * 设置编码Context的hwframe context
             * */

            /*if ( set_hwframe_ctx_cuda(enc_ctx, *resultsink_ctx) < 0) {
              av_log(NULL,AV_LOG_ERROR, "Failed to set hwframe context.\n");
              ret = AVERROR_UNKNOWN;
              goto end;
              } 
              */
          }else{
            enc_ctx->pix_fmt = AV_PIX_FMT_YUV420P;

          }                                      
          if(ofmt_ctx->oformat->flags & AVFMT_GLOBALHEADER){
            enc_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

          }

          /*设置enc_ctx的视频
          */
        }else if(in_codecpar->codec_type==AVMEDIA_TYPE_AUDIO){
          enc_ctx->sample_rate=input_streams[nb_input_streams-1]->dec_ctx->sample_rate;

          /*需要通过声道数找默认的声道布局，不然会出现aac 5.1(side)
           * */

          if(task_handle_process_info->audio_channels==0){         
            enc_ctx->channels=input_streams[nb_input_streams-1]->dec_ctx->channels;
          }else{
            enc_ctx->channels=task_handle_process_info->audio_channels;
          }

          enc_ctx->channel_layout=av_get_default_channel_layout(enc_ctx->channels);
          //enc_ctx->channel_layout=AV_CH_LAYOUT_7POINT1_WIDE;            
          enc_ctx->time_base = input_streams[nb_input_streams-1]->dec_ctx->time_base;

          av_log(NULL,AV_LOG_DEBUG,"audio stream time base:{%d %d} sample_rate:%d channel_layout:%d channels:%d\n",enc_ctx->time_base.den,enc_ctx->time_base.num,enc_ctx->sample_rate,enc_ctx->channel_layout,enc_ctx->channels);
          //enc_ctx->strict_std_compliance=-2;
          //rtsp只支持acc音频编码,acc编码的采样格式为flp
          if(!strcmp(enc_ctx->codec->name,"aac")){
            //aac编码参数设置
            enc_ctx->sample_fmt=AV_SAMPLE_FMT_FLTP;
          }else if(!strcmp(enc_ctx->codec->name,"libfdk_aac")){
            enc_ctx->sample_fmt=AV_SAMPLE_FMT_S16;



          }

          //enc_ctx->sample_fmt=AV_SAMPLE_FMT_FLTP;
          //enc_ctx->sample_fmt=AV_SAMPLE_FMT_S16;
          //enc_ctx->bit_rate=480000; 
          //enc_ctx->bit_rate=input_streams[nb_input_streams-1]->dec_ctx->bit_rate;

          //enc_ctx->profile=FF_PROFILE_AAC_MAIN;
          //enc_ctx->bit_rate_tolerance=100000;
          //音频设置VBR,对于dts和trueHD等多声道音频，建议设置动态码率,提升音频编码速度导致的卡顿
          if(task_handle_process_info&&task_handle_process_info->encodec_para&&(task_handle_process_info->encodec_para->aq_min>0||task_handle_process_info->encodec_para->aq_max>0)){
            //enc_ctx->qmax=task_handle_process_info->encodec_para->vq_max;
            enc_ctx->flags|=AV_CODEC_FLAG_QSCALE;
            enc_ctx->qmin=task_handle_process_info->encodec_para->aq_min;
            enc_ctx->qmax=task_handle_process_info->encodec_para->aq_max;

          }

          //设置音频滤镜描述 
          snprintf(afilters_descr_buf, sizeof(afilters_descr_buf), "aformat=sample_fmts=%s",av_get_sample_fmt_name(enc_ctx->sample_fmt));
          afilters_descr=afilters_descr_buf;


        }else{
          continue;
        }

        if(in_codecpar->codec_type==AVMEDIA_TYPE_AUDIO){
          printf("audio encoder name %s \n",enc_ctx->codec->name);


          if(!strcmp(enc_ctx->codec->name,"aac")){
            //aac编码参数设置
            //enc_ctx->sample_fmt=AV_SAMPLE_FMT_FLTP;

            av_dict_set(&output_stream->encoder_opts,"aac_pred","1",0);
            av_dict_set(&output_stream->encoder_opts,"aac_coder","2",0);
            //
            //
          }
          if(!strcmp(enc_ctx->codec->name,"libfdk_aac")){

            //libfkd-aac 设置 libfkd-aac只支持s16的采样格式
            av_dict_set(&output_stream->encoder_opts,"header_period","100",0);
            av_dict_set(&output_stream->encoder_opts,"latm","1",0);
            //av_dict_set(&output_stream->encoder_opts,"vbr","5",0);
            //enc_ctx->sample_fmt=AV_SAMPLE_FMT_S16;

            av_dict_set(&output_stream->encoder_opts,"flags","+global_header",0);

            //av_dict_set(&output_stream->encoder_opts,"profile","(lc)",0);

          }
        }



        if(in_codecpar->codec_type==AVMEDIA_TYPE_VIDEO){
          if(if_hw){
            if(input_streams[nb_input_streams-1]->dec_ctx->hw_device_ctx){
              enc_ctx->hw_device_ctx=av_buffer_ref(input_streams[nb_input_streams-1]->dec_ctx->hw_device_ctx);
            }else if(av_hwdevice_ctx_create(&enc_ctx->hw_device_ctx, AV_HWDEVICE_TYPE_CUDA, NULL, NULL, 0)<0){
              av_log(NULL,AV_LOG_ERROR,"Failed to create CUDA device for encoder\n");
            }
            //需要重新设置hw_frames_ctx否则无法修改hw_frames_ctx的sw_format
            //(*enc_ctx)->hw_frames_ctx=av_buffer_ref(frame->hw_frames_ctx);
            //if(0){
            if ( set_hwframe_ctx(enc_ctx, enc_ctx->hw_device_ctx) < 0) {
              av_log(NULL,AV_LOG_ERROR, "Failed to set hwframe context.\n");
            } 
          }
          //((AVHWFramesContext *)((*enc_ctx)->hw_frames_ctx->data))->sw_format=AV_PIX_FMT_YUV420P;

          //av_dict_set(&output_stream->encoder_opts,"preset","p1",0);
          if(task_handle_process_info&&task_handle_process_info->encodec_para&&task_handle_process_info->encodec_para->v_preset){

            av_dict_set(&output_stream->encoder_opts,"preset",task_handle_process_info->encodec_para->v_preset,0);
            //av_dict_set(&output_stream->encoder_opts,"tune","ull",0)};
          };
          /* nvenc 默认开 B 帧时会输出约 -1.1e7（≈-125 秒）的起始 dts，
           * 推到 mpegts/RTSP 会造成 DTS 回绕和音画错位，这里关掉 B 帧。 */
          if (if_hw && output_stream->enc && strstr(output_stream->enc->name, "nvenc")) {
            av_dict_set(&output_stream->encoder_opts, "b_frames", "0", 0);
            enc_ctx->max_b_frames = 0;
            enc_ctx->has_b_frames = 0;
          }
          //nvenc的preset不宜过低，过低也将出现视频卡顿

          // }
      }

      if(1){ 
        //    if(in_codecpar->codec_type!=AVMEDIA_TYPE_VIDEO){
        /*打开编码Context
        */
        if ((ret = avcodec_open2(enc_ctx, output_stream->enc,&output_stream->encoder_opts )) < 0) {
          av_log(NULL,AV_LOG_ERROR,"open codec faile %d \n",ret);
          goto end;
        }  

        //从编码Context拷贝参数给输出流,必须在avcodec_open2之后再设置输出流参数;
        ret = avcodec_parameters_from_context(out_stream->codecpar,enc_ctx );
        if(ret < 0){
          av_log(NULL,AV_LOG_ERROR, "Failed to copy codec parameters\n");
          goto end;
        }




      }}else{

        //不编解码仅有Packet转发
        ret = avcodec_parameters_copy(out_stream->codecpar, in_codecpar);
        if (ret < 0) {
          av_log(NULL,AV_LOG_ERROR, "Failed to copy codec parameters\n");
          goto end;
        }

      } 

    }}

    /* 热切换：预留一个字幕输入流空槽，保证初始未选字幕（subtitle_index=-1）
     * 的任务后续也能原地切到内嵌字幕，而无需 realloc input_streams 使视频线程
     * 缓存的数组指针失效。 */
    {
      bool has_sub_slot = false;
      for (int si = 0; si < nb_input_streams; si++) {
        if (input_streams[si] && input_streams[si]->st &&
            input_streams[si]->st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
          has_sub_slot = true;
          break;
        }
      }
      if (!has_sub_slot)
        GROW_ARRAY(input_streams, nb_input_streams);
    }
    //打印输出流信息
    av_dump_format(ofmt_ctx, 0, rtsp_push_path, 1);
    //打开输出流文件
    //

    if (!(ofmt->flags & AVFMT_NOFILE)) {
      ret = avio_open(&ofmt_ctx->pb, rtsp_push_path, AVIO_FLAG_WRITE);
      if (ret < 0) {
        av_log(ofmt_ctx,AV_LOG_ERROR, "Could not open output file '%s'", rtsp_push_path);
        goto end;
      }
    }
    //写入流头部信息
    ret = avformat_write_header(ofmt_ctx, &options);
    if (ret < 0) {
      av_log(ofmt_ctx,AV_LOG_ERROR, "Error occurred when opening output file %d \n", ret);
      goto end;
    }
    output_header_written = true;

    /* 提前初始化动态文本字幕渲染器，避免首条字幕早于首个视频解码帧时 ass 仍为 NULL */
    if (filter_graph_des->subtitle_stream_index >= 0 && !filter_graph_des->sub_frame) {
      for (int oi = 0; oi < nb_output_streams; oi++) {
        if (output_streams[oi] && output_streams[oi]->enc_ctx &&
            output_streams[oi]->enc_ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
          init_dynamic_subtitle_ass(filter_graph_des,
                                    output_streams[oi]->enc_ctx->width,
                                    output_streams[oi]->enc_ctx->height);
          break;
        }
      }
    }
    /*完成编解码context设置,开始读取packet，并逐packet处理
    */

    AVStream *in_stream, *out_stream;
    InputStream *ist;

    AVPacket *queue_video_pkt,*queue_audio_pkt;

    /* 热切换续播：seek 后可能落回更早的关键帧，控速基准改为「首包 pts 对齐当前时刻」，
     * 否则 rate_emu 会按绝对 pts 等待（续播 60s 就干等 60s）或快进追赶。普通任务保持原逻辑。 */
    bool resume_rate_reanchor = task_handle_process_info && task_handle_process_info->control &&
                                task_handle_process_info->control->resume_seek_ms > 0;
    for (i = 0; i < nb_input_streams; i++) {
      if (input_streams && input_streams[i])
        input_streams[i]->rate_anchored = !resume_rate_reanchor;
    }

    //bool retry =true;


    // ret=handle_seek(ifmt_ctx,task_handle_process_info->control->seek_time );
    //task_handle_process_info->control->seek_time=0x00;
    //循环读取packet,直到接到任务取消信号

    while (!task_handle_process_info->control->task_cancel) {
      /* 热切换：音频原地切换请求。
       * 只替换音频解码链并保持视频/输出/RTSP 连接不变；失败时回报监督线程走整代软重建。 */
      TaskHandleProcessControl *ctl_audio = task_handle_process_info->control;
      if (ctl_audio && __atomic_load_n(&ctl_audio->audio_switch_req, __ATOMIC_ACQUIRE)) {
        int target_audio = __atomic_load_n(&ctl_audio->audio_switch_index, __ATOMIC_RELAXED);
        __atomic_store_n(&ctl_audio->audio_switch_req, 0, __ATOMIC_RELEASE);
        int swrc = -1;
        if (!ctl_audio->task_cancel) {
          swrc = hs_try_inplace_audio_switch(ifmt_ctx, input_streams, nb_input_streams,
                                             output_streams, nb_output_streams,
                                             stream_mapping, stream_mapping_size,
                                             if_hw, type, hw_device_ctx, target_audio,
                                             audio_pkt_queue, &aid, &has_start_audio_handle,
                                             &audio_thread_arg, afilter_graph,
                                             abuffersrc_ctx, abuffersink_ctx);
        }
        if (swrc != 0)
          av_log(NULL, AV_LOG_WARNING, "hot_switch: in-place audio switch failed (%d), fallback to rebuild\n", swrc);
        __atomic_store_n(&ctl_audio->audio_switch_ret, swrc, __ATOMIC_RELAXED);
        __atomic_store_n(&ctl_audio->audio_switch_done, 1, __ATOMIC_RELEASE);
        if (swrc != 0)
          continue; /* 由监督线程决定回退 */
      }

      /* 热切换：字幕原地切换请求。
       * 只替换字幕解码/渲染上下文，视频编码器、输出封装和 RTSP 发布会话保持不变，
       * 避免 lalserver 旧订阅者被中途换源导致客户端 HEVC POC 错乱。 */
      TaskHandleProcessControl *ctl_sub = task_handle_process_info->control;
      if (ctl_sub && __atomic_load_n(&ctl_sub->sub_switch_req, __ATOMIC_ACQUIRE)) {
        int target_sub = __atomic_load_n(&ctl_sub->sub_switch_index, __ATOMIC_RELAXED);
        char sub_path[512] = {0};
        char sub_charenc[64] = {0};
        snprintf(sub_path, sizeof(sub_path), "%s", ctl_sub->sub_switch_path);
        snprintf(sub_charenc, sizeof(sub_charenc), "%s", ctl_sub->sub_switch_charenc);
        __atomic_store_n(&ctl_sub->sub_switch_req, 0, __ATOMIC_RELEASE);
        int swrc = -1;
        if (!ctl_sub->task_cancel) {
          int enc_w = 0, enc_h = 0;
          for (int oi = 0; oi < nb_output_streams; oi++) {
            if (output_streams[oi] && output_streams[oi]->enc_ctx &&
                output_streams[oi]->enc_ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
              enc_w = output_streams[oi]->enc_ctx->width;
              enc_h = output_streams[oi]->enc_ctx->height;
              break;
            }
          }
          swrc = hs_try_inplace_subtitle_switch(ifmt_ctx, input_streams, nb_input_streams,
                                                stream_mapping, stream_mapping_size,
                                                type, hw_device_ctx, filter_graph_des,
                                                &sub_frame, target_sub, sub_path,
                                                sub_charenc, enc_w, enc_h);
        }
        if (swrc != 0)
          av_log(NULL, AV_LOG_WARNING, "hot_switch: in-place subtitle switch failed (%d), fallback to rebuild\n", swrc);
        __atomic_store_n(&ctl_sub->sub_switch_ret, swrc, __ATOMIC_RELAXED);
        __atomic_store_n(&ctl_sub->sub_switch_done, 1, __ATOMIC_RELEASE);
        if (swrc != 0)
          continue;
      }

      /* 热切换：Logo 原地切换请求。
       * 主循环只加载新 Logo 帧并原子替换模板帧，再通知视频线程在下一帧前重建滤镜图；
       * 视频编码器、输出封装和 RTSP 发布会话保持不变。 */
      TaskHandleProcessControl *ctl_logo = task_handle_process_info->control;
      if (ctl_logo && __atomic_load_n(&ctl_logo->logo_switch_req, __ATOMIC_ACQUIRE)) {
        char logo_path[1024] = {0};
        snprintf(logo_path, sizeof(logo_path), "%s", ctl_logo->logo_switch_path);
        __atomic_store_n(&ctl_logo->logo_switch_req, 0, __ATOMIC_RELEASE);
        int lwrc = -1;
        if (!ctl_logo->task_cancel && logo_path[0]) {
          AVRational ltb = {0}, lfr = {0};
          AVFrame *nf = get_frame_from_jpeg_or_png_file2(logo_path, &ltb, &lfr);
          if (nf) {
            AVFrame *old = __atomic_exchange_n(filter_graph_des->logo_frame, nf, __ATOMIC_ACQ_REL);
            if (old && filter_graph_des->logo_retired_count < 64) {
              filter_graph_des->logo_retired[filter_graph_des->logo_retired_count++] = old;
            }
            __atomic_store_n(&filter_graph_des->logo_rebuild_req, 1, __ATOMIC_RELEASE);
            lwrc = 0;
            av_log(NULL, AV_LOG_INFO, "hot_switch: in-place logo loaded %dx%d from '%s'\n",
                   nf->width, nf->height, logo_path);
          } else {
            av_log(NULL, AV_LOG_WARNING, "hot_switch: in-place logo load failed: '%s'\n", logo_path);
          }
        }
        __atomic_store_n(&ctl_logo->logo_switch_ret, lwrc, __ATOMIC_RELAXED);
        __atomic_store_n(&ctl_logo->logo_switch_done, 1, __ATOMIC_RELEASE);
        if (lwrc != 0)
          continue;
      }

      /*处理控制速度
      */




      if (rate_emu) {
        bool if_read_packet=true;

        for (i = 0; i < nb_input_streams; i++) {
          //  for(i=0;i<1;i++){
          ist = input_streams[i];
          if (!ist)
            continue;
          if (!ist->rate_anchored)
            continue; /* 热切换新代：等首包到来后再按首包 pts 建控速基准 */
          int64_t pts=av_rescale_q(ist->dts, ist->st->time_base, AV_TIME_BASE_Q);
          //此处的当前packet的pts时间要选择dts，不然会出现卡帧情况;
          int64_t current_timestap=av_gettime_relative();
          int64_t now = current_timestap-ist->start;
          /* 输入抖动/网络停顿恢复后，若落后或超前墙钟超过 5s，重新对齐控速基准，
           * 避免主循环为追进度把十几秒内容瞬间灌给编码器/RTSP（客户端表现为快进/卡顿）。 */
          int64_t rate_lag = now - pts;
          if (rate_lag > 5 * (int64_t)AV_TIME_BASE || rate_lag < -5 * (int64_t)AV_TIME_BASE) {
            av_log(NULL, AV_LOG_WARNING,
                   "rate_emu resync stream %d: lag=%" PRId64 "ms, reset pacing anchor\n",
                   i, rate_lag / 1000);
            ist->start = current_timestap - pts;
            now = pts;
          }
          //printf("&&&&&&&&&&& %d %"PRId64" %"PRId64"  %"PRId64" %d \n",i,pts,now,ist->start,pts-now);
          //
          //

          //if(i==0){
          //控设置视频流缓存的时间,高帧率视频需要调大设置缓冲时间
          int cache_time=0.0;//-1 - 1
          //TS设置缓冲1个AV_TIME_BASE
          if (pts > now+AV_TIME_BASE*cache_time){

            if_read_packet=false;
            //printf("************************* count_1:%d \n",count_1);

            //count_1++;
            //                    break;
          }
          // if (pts > now&&i==1){

          //                  if_read_packet=false;
          //printf("************************* count_1:%d \n",count_1);

          //count_1++;
          //                    break;
          //                }


          /*}else{
          // if (pts > now+(input_streams[1]->start-input_streams[0]->start)-1){
          if (pts > now){
          if_read_packet=false;
          //printf("************************* count_2:%d  %"PRId64"\n",count_2,now+(input_streams[1]->start-input_streams[0]->start));
          count_2++;
          break;
          }

          }*/
        };
        if (!if_read_packet){
          // printf("************************* %d %d  %f \n",count_1,count_2,0);
          continue;
        }


        };


        //printf("&&&&&&&&&&&2  %"PRId64" %"PRId64"  %"PRId64" %d \n",pkt->pts,pkt->dts,pkt,ret);

        /*从输入流读取帧，保存到pkt
         * */
        ret = av_read_frame(ifmt_ctx, pkt); 
        //printf("&&&&&&&&&&&3  %"PRId64" %"PRId64"  %"PRId64" %d \n",pkt->pts,pkt->dts,0,pkt->stream_index);
        if (ret == AVERROR(EAGAIN)) {


          continue;
        }else if(ret == AVERROR_EOF){


          task_handle_process_info->handled_rate=1.00;

          if (video_pkt_queue && *video_pkt_queue)
            av_thread_message_queue_set_err_recv(*video_pkt_queue,AVERROR_EOF);
          if (audio_pkt_queue && *audio_pkt_queue)
            av_thread_message_queue_set_err_recv(*audio_pkt_queue,AVERROR_EOF);

          /* 只 join 真正创建过的线程：没有音频流的片源 aid 是无效句柄 */
          if (has_start_video_handle) {
            ret =pthread_join(vid,NULL);
            if(ret){
              av_log(NULL, AV_LOG_ERROR, "close video recv thread failed!\n");
            }
            has_start_video_handle=false;
          }
          if (has_start_audio_handle) {
            ret =pthread_join(aid,NULL);
            has_start_audio_handle=false;
            if(ret){
              av_log(NULL, AV_LOG_ERROR, "close audio recv thread failed!\n");
            }
          }
          goto end;

        }
        if (ret < 0) {
          fprintf(stderr, "Error muxing packet\n");
          break;
        }  



        in_stream  = ifmt_ctx->streams[pkt->stream_index];

        if (pkt->stream_index >= stream_mapping_size ||
            stream_mapping[pkt->stream_index] < 0) {
          //printf("pass 1 packet\n");
          av_packet_unref(pkt);

          continue;
        }

        log_packet(ifmt_ctx, pkt, "in-2");

        if(pkt->dts==AV_NOPTS_VALUE){
          pkt->dts=pkt->pts;
        }

        /*处理控速
         * */
        if (rate_emu) {
          ist = input_streams[stream_mapping[pkt->stream_index]];
          if (pkt != NULL && pkt->dts != AV_NOPTS_VALUE) {
            //ist->next_dts = ist->dts = av_rescale_q(pkt->dts, in_stream->time_base, AV_TIME_BASE_Q);
            ist->next_dts = ist->dts =pkt->dts;}
          if (!ist->rate_anchored) {
            int64_t first_pts_us = (pkt && pkt->dts != AV_NOPTS_VALUE)
                ? av_rescale_q(pkt->dts, ist->st->time_base, AV_TIME_BASE_Q) : 0;
            ist->start = av_gettime_relative() - first_pts_us;
            ist->rate_anchored = true;
          }
          ist->next_pts = ist->pts =pkt->pts;
          //ist->next_pts = ist->pts = av_rescale_q(pkt->pts, in_stream->time_base, AV_TIME_BASE_Q);            }
        }

        /*处理视频的解码和编码
         *
         */
        if (ifcodec&&(ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_VIDEO||ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_AUDIO||ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_SUBTITLE)){

          //处理视频解编码
          if(ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_VIDEO){

            int64_t cur_pos_us = av_rescale_q(pkt->pts,ifmt_ctx->streams[pkt->stream_index]->time_base,AV_TIME_BASE_Q);
            if (cur_pos_us > task_handle_process_info->pass_duration)
              task_handle_process_info->pass_duration = cur_pos_us;
            task_handle_process_info->handled_rate=(float)task_handle_process_info->pass_duration/(float)task_handle_process_info->total_duration;


            //转换time_base,从steam->enc_ctx
            if (pkt->data!=NULL) {


              av_packet_rescale_ts(pkt,input_streams[stream_mapping[pkt->stream_index]]->st->time_base,output_streams[stream_mapping[pkt->stream_index]]->enc_ctx->time_base);

            }
            //printf("&&&&&&&&&&& vid:%d \n",vid);
            if(!has_start_video_handle){

              HandleVideoThreadArg *handle_arg=(HandleVideoThreadArg *)av_mallocz(sizeof(HandleVideoThreadArg));

              //mallocz分配内存的sizeof一定要写规范
              //handle_arg->pkt=pkt;
              handle_arg->out_pkt=out_pkt;
              handle_arg->frame=frame;
              handle_arg->dec_ctx=input_streams[stream_mapping[pkt->stream_index]]->dec_ctx;
              handle_arg->enc_ctx=&output_streams[stream_mapping[pkt->stream_index]]->enc_ctx;
              handle_arg->fmt_ctx=ifmt_ctx;
              handle_arg->ofmt_ctx=ofmt_ctx;
              handle_arg->out_stream_index=stream_mapping[pkt->stream_index];
              handle_arg->handle_interleaved_write_frame=handle_interleaved_write_frame;
              handle_arg->input_streams=input_streams;
              handle_arg->stream_mapping=stream_mapping;
              handle_arg->filter_graph=filter_graph;
              handle_arg->mainsrc_ctx=mainsrc_ctx;
              handle_arg->logo_ctx=logo_ctx;
              handle_arg->subtitle_ctx=subtitle_ctx;
              handle_arg->resultsink_ctx=resultsink_ctx;
              handle_arg->filter_graph_des=filter_graph_des;
              handle_arg->output_streams=output_streams;
              handle_arg->video_pkt_queue=video_pkt_queue;
              //handle_arg->audio_pkt_queue=NULL;

              for(int i=0;i<DEFAULT_VIDEO_THREADS;i++){
                //ret=pthread_create(&vid,NULL,only_dec_enc_native_cuda_video_codec_thread_func,handle_arg);
                ret=pthread_create(&vid,NULL,all_subtitle_logo_native_video_codec_thread_func,handle_arg);

                if(ret!=0){

                  goto end;

                }else{
                  //has_start_video_handle=true;
                }



              }
              has_start_video_handle=true;

            }
            //printf("*************************1 %d   \n",pkt);
            //printf("*************************1 %d   \n",pkt);
            //av_usleep(10000);
            queue_video_pkt=av_packet_alloc();
            //     printf("*************************2 %d    \n");
            if(!queue_video_pkt){


              //av_packet_unref(pkt);
              break;
            }





            //printf("&&&&&&&&&&& %d %"PRId64" %"PRId64"  %"PRId64" %d \n",pkt->pts,pkt->dts);
            av_packet_move_ref(queue_video_pkt, pkt);
            //printf("*************************1 %d   \n",pkt);
            //av_packet_unref(pkt);
            //printf("&&&&&&&&&&&  %"PRId64" %"PRId64"  %"PRId64" %d \n",queue_video_pkt->pts,queue_video_pkt->dts);





            //处理滤镜 

            int64_t send_dts = queue_video_pkt->dts;
            void *send_ptr = (void *)queue_video_pkt;
            ret=av_thread_message_queue_send(*video_pkt_queue, &queue_video_pkt, 0);
            if(ret<0){
              //av_packet_free(queue_pkt);

              av_log(NULL,AV_LOG_ERROR,"video pkt send to queue failed!\n");
              break;
            }else if(ret==AVERROR(EAGAIN)){
              av_log(NULL,AV_LOG_INFO,"video pkt send to queue EAGAIN :%d\n",ret);

              //av_usleep(10000);
              continue;

            }else{
              av_log(NULL,AV_LOG_INFO,"video pkt send to queue :%"PRId64" %p\n",send_dts,send_ptr);
              //av_packet_unref(pkt);
              continue;

            }


            continue;
            /*ret=(*handle_video_complex_filter)(pkt,out_pkt,frame,input_streams[stream_mapping[pkt->stream_index]]->dec_ctx,&output_streams[stream_mapping[pkt->stream_index]]->enc_ctx,ifmt_ctx,ofmt_ctx,stream_mapping[pkt->stream_index],handle_interleaved_write_frame,input_streams,stream_mapping,filter_graph,mainsrc_ctx,logo_ctx,subtitle_ctx,resultsink_ctx,filter_graph_des, output_streams);
              if (ret == AVERROR(EAGAIN)) {

              continue;
              }else if (ret != 0) {
              av_log(ifmt_ctx,AV_:1LOG_ERROR, "handle video codec faile\n");

              continue;
              }else{

              continue;
              }
              */



          }

          //处理音频解编码
          if(ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_AUDIO&&(handle_audio_codec!=NULL||handle_audio_complex_filter!=NULL)){

            log_packet(ifmt_ctx, pkt, "in");

            //转换time_base,从steam->enc_ctx
            if (pkt->data!=NULL) {
              av_packet_rescale_ts(pkt,input_streams[stream_mapping[pkt->stream_index]]->st->time_base,output_streams[stream_mapping[pkt->stream_index]]->enc_ctx->time_base);
            }
            if(!has_start_audio_handle){

              HandleAudioThreadArg *handle_arg=(HandleAudioThreadArg *)av_mallocz(sizeof(HandleAudioThreadArg));

              //mallocz分配内存的sizeof一定要写规范
              //handle_arg->pkt=pkt;
              handle_arg->out_pkt=out_pkt;
              handle_arg->frame=frame;
              handle_arg->dec_ctx=input_streams[stream_mapping[pkt->stream_index]]->dec_ctx;
              handle_arg->enc_ctx=&output_streams[stream_mapping[pkt->stream_index]]->enc_ctx;
              handle_arg->fmt_ctx=ifmt_ctx;
              handle_arg->ofmt_ctx=ofmt_ctx;
              handle_arg->out_stream_index=stream_mapping[pkt->stream_index];
              handle_arg->handle_interleaved_write_frame=handle_interleaved_write_frame;
              handle_arg->input_streams=input_streams;
              handle_arg->stream_mapping=stream_mapping;
              handle_arg->filter_graph=afilter_graph;
              //handle_arg->mainsrc_ctx=mainsrc_ctx;
              //handle_arg->logo_ctx=logo_ctx;
              //handle_arg->subtitle_ctx=subtitle_ctx;
              handle_arg->buffersink_ctx=abuffersink_ctx;
              handle_arg->buffersrc_ctx=abuffersrc_ctx;

              //handle_arg->filter_graph_des=filter_graph_des;
              handle_arg->output_streams=output_streams;
              handle_arg->afilter_desrc=afilters_descr;
              //handle_arg->video_pkt_queue=video_pkt_queue;
              handle_arg->audio_pkt_queue=audio_pkt_queue;
              audio_thread_arg=handle_arg;

              for(int i=0;i<DEFAULT_AUDIO_THREADS;i++){
                ret=pthread_create(&aid,NULL,filter_audio_codec_thread_func,handle_arg);
                if(ret!=0){

                  goto end;

                }else{
                  //    has_start_audio_handle=true;
                }



              }

              has_start_audio_handle=true;
            }
            //printf("*************************1 %d   \n",pkt);
            //printf("*************************1 %d   \n",pkt);
            //av_usleep(10000);
            queue_audio_pkt=av_packet_alloc();
            //     printf("*************************2 %d    \n");
            if(!queue_audio_pkt){


              //av_packet_unref(pkt);
              break;
            }





            //printf("&&&&&&&&&&& %d %"PRId64" %"PRId64"  %"PRId64" %d \n",pkt->pts,pkt->dts);
            av_packet_move_ref(queue_audio_pkt, pkt);
            //printf("*************************1 %d   \n",pkt);
            //av_packet_unref(pkt);
            //printf("&&&&&&&&&&&  %"PRId64" %"PRId64"  %"PRId64" %d \n",queue_audio_pkt->pts,queue_audio_pkt->dts);





            //处理滤镜 

            int64_t send_dts = queue_audio_pkt->dts;
            void *send_ptr = (void *)queue_audio_pkt;
            ret=av_thread_message_queue_send(*audio_pkt_queue, &queue_audio_pkt, 0);
            if(ret<0){
              //av_packet_free(queue_pkt);

              av_log(NULL,AV_LOG_ERROR,"audio pkt send to queue failed!\n");
              break;
            }else if(ret==AVERROR(EAGAIN)){
              av_log(NULL,AV_LOG_INFO,"audio pkt send to queue EAGAIN :%d\n",ret);

              //av_usleep(10000);
              continue;

            }else{
              av_log(NULL,AV_LOG_INFO,"audio pkt send to queue :%"PRId64" %p\n",send_dts,send_ptr);
              //av_packet_unref(pkt);
              continue;

            }


            continue;

            //ret=audio_pts=(*handle_audio_complex_filter)(pkt,out_pkt,frame,input_streams[stream_mapping[pkt->stream_index]]->dec_ctx,&output_streams[stream_mapping[pkt->stream_index]]->enc_ctx,ifmt_ctx,ofmt_ctx,stream_mapping[pkt->stream_index],handle_interleaved_write_frame,input_streams,stream_mapping,audio_pts,output_streams,abuffersrc_ctx,abuffersink_ctx,afilter_graph,afilters_descr );


            /*if (ret == AVERROR(EAGAIN)) {
              continue;
              }else if (ret < 0) {
              av_log(ifmt_ctx,AV_LOG_ERROR, "handle audio codec faile\n");

              continue;
              }
              continue;*/

          }
          //处理字幕解编码
          if(ifmt_ctx->streams[pkt->stream_index]->codecpar->codec_type==AVMEDIA_TYPE_SUBTITLE&&(handle_subtitle_codec!=NULL)){

            //log_packet(ifmt_ctx, pkt, "in");

            //转换time_base,从steam->enc_ctx
            /*if (pkt->data!=NULL) {
              av_packet_rescale_ts(pkt,input_streams[stream_mapping[pkt->stream_index]]->st->time_base,AV_TIME_BASE_Q);
              }
              */
            int sub_slot = stream_mapping[pkt->stream_index];
            if (sub_slot < 0 || sub_slot >= nb_input_streams || !input_streams[sub_slot]) {
              continue;
            }
            if (filter_graph_des->sub_lock_init)
              pthread_mutex_lock(&filter_graph_des->sub_lock);
            ret=(*handle_subtitle_codec)(pkt,filter_graph_des->sub_frame,input_streams[sub_slot]->dec_ctx,ifmt_ctx,stream_mapping,input_streams,output_streams,filter_graph_des->ass );
            if (filter_graph_des->sub_lock_init)
              pthread_mutex_unlock(&filter_graph_des->sub_lock);


            if (ret == AVERROR(EAGAIN)) {
              continue;
            }else if (ret < 0) {
              av_log(ifmt_ctx,AV_LOG_ERROR, "handle audio codec faile\n");

              continue;
            }
            continue;
          }

        }else{
          out_pkt=pkt;
          //直接输出packet 
          ret=simple_interleaved_write_frame_func(pkt,out_pkt,frame,dec_ctx,&enc_ctx,ifmt_ctx,ofmt_ctx,stream_mapping,output_streams);
          if(ret<0){
            av_log(ofmt_ctx,AV_LOG_ERROR,"interleaved write error:%d",ret);
            goto end;
          }
        }
        av_packet_unref(pkt);
        av_packet_unref(out_pkt);
        av_frame_unref(frame);
      }

end:
      /* 取消/结束时先把解码线程停掉再释放 dec_ctx：
       * cuvid 硬解在 avcodec_send_packet 里会回调显示队列，上下文被释放后再回调会 use-after-free。 */
      if (has_start_video_handle) {
        if (video_pkt_queue && *video_pkt_queue)
          av_thread_message_queue_set_err_recv(*video_pkt_queue, AVERROR_EOF);
        pthread_join(vid, NULL);
        has_start_video_handle = false;
      }
      if (has_start_audio_handle) {
        if (audio_pkt_queue && *audio_pkt_queue)
          av_thread_message_queue_set_err_recv(*audio_pkt_queue, AVERROR_EOF);
        pthread_join(aid, NULL);
        has_start_audio_handle = false;
      }

      av_frame_free(&frame);
      av_frame_free(&new_logo_frame);
      for (int ri = 0; ri < filter_graph_des->logo_retired_count; ri++)
        av_frame_free(&filter_graph_des->logo_retired[ri]);
      av_log(NULL,AV_LOG_INFO,"free frame & new_logo_frame:  \n");
      if(sub_frame)
        free_subtitle_frame(sub_frame);

      av_log(NULL,AV_LOG_INFO,"free sub_frame: \n");
      avformat_close_input(&ifmt_ctx);
      avformat_free_context(ifmt_ctx);
      av_log(NULL,AV_LOG_INFO,"free ifmt_ctx: \n");

      /* close output：必须先写 trailer（FLV 会写 EOS tag，需要 pb），再关 AVIO。
       * 顺序反了会在 flv_write_trailer -> avio_w8(pb=NULL) 崩溃。 */
      if (ofmt_ctx) {
        /* RTSP muxer 带 AVFMT_NOFILE，但必须调 write_trailer 才会发 TEARDOWN 并关闭
         * rtsp_hd 连接；否则 lal 侧发布会话残留，下一代会因 stream already exist 失败。 */
        if (output_header_written)
          av_write_trailer(ofmt_ctx);
        if (ofmt_ctx->pb)
          avio_closep(&ofmt_ctx->pb);
      }


      avformat_free_context(ofmt_ctx);
      av_log(NULL,AV_LOG_INFO,"free ofmt_ctx: \n");

      av_packet_free(&pkt);
      av_packet_free(&out_pkt);
      av_log(NULL,AV_LOG_INFO,"free pkt & out_pkt: \n");

      //av_buffer_unref(hw_device_ctx);

      av_log(NULL,AV_LOG_INFO,"free hw_device_ctx \n");


      //av_buffer_unref();

      //释放输入流的解码AVCodec_Context

      av_log(NULL,AV_LOG_INFO,"free dec_ctx total: %d \n",nb_input_streams);
      for(int i=0;i<nb_input_streams;i++){
        if (!input_streams[i] || !input_streams[i]->dec_ctx)
          continue;

        //av_buffer_unref(&input_streams[i]->dec_ctx->hw_frames_ctx);


        if(&input_streams[i]->dec_ctx->hw_device_ctx)
          av_buffer_unref(&input_streams[i]->dec_ctx->hw_device_ctx);

        //avcodec_close(input_streams[i]->dec_ctx);
        av_log(NULL,AV_LOG_INFO,"free dec_ctx num:%d \n",i);

        avcodec_free_context(&input_streams[i]->dec_ctx);

      }
      av_log(NULL,AV_LOG_INFO,"free enc_ctx total: %d \n",nb_output_streams);

      //释放输出流的编码AVCodec_Context
      for(int i=0;i<nb_output_streams;i++){

        if(&output_streams[i]->enc_ctx->hw_frames_ctx){

          //先释放CUDA的hw_frames_ctx
          av_log(NULL,AV_LOG_INFO,"free enc_ctx hw_frames_ctx num:%d \n",i);
          av_buffer_unref(&output_streams[i]->enc_ctx->hw_frames_ctx);
        }
        //avcodec_close(output_streams[i]->enc_ctx);
        //
        //avcodec_close(output_streams[i]->enc_ctx);
        //
        //
        //output_streams[i]->enc_ctx->hw_device_ctx=NULL;
        if(&output_streams[i]->enc_ctx->hw_device_ctx){
          //av_buffer_unref(&output_streams[i]->enc_ctx->hw_device_ctx);
          avcodec_free_context(&output_streams[i]->enc_ctx);
          av_log(NULL,AV_LOG_INFO,"free enc_ctx num:%d \n",i);
          ;
        };

      }

      //if(filter_graph_des->main_src_hw_frames_ctx&&*(filter_graph_des->main_src_hw_frames_ctx))
      //   av_buffer_unref(filter_graph_des->main_src_hw_frames_ctx);
      //  av_log(NULL,AV_LOG_INFO,"free main_src_hw_frames_ctx \n");


      if(ret!=AVERROR(ECONNREFUSED)&&0){

        avfilter_free(*mainsrc_ctx);
        avfilter_free(*logo_ctx);
        avfilter_free(*subtitle_ctx);
        avfilter_free(*resultsink_ctx);



      }

      av_log(NULL,AV_LOG_INFO,"free mainsrc_ctx & logo_ctx & subtitle_ctx & resultsink_ctx \n");


      //释放滤镜
      //
      //for(int i=0;i<(*filter_graph)->nb_filters;i++){
      //av_buffer_unref(&(*filter_graph)-filters[i]->hw_device_ctx);
      //(*filter_graph)->filters[i]->hw_device_ctx=av_buffer_ref(dec_ctx->hw_device_ctx);

      //}
      if(filter_graph){
        avfilter_graph_free(filter_graph);
        av_log(NULL,AV_LOG_INFO,"free filter_graph \n");
      }
      //(*filter_graph)->

      if(filter_graph_des->main_src_hw_frames_ctx&&*(filter_graph_des->main_src_hw_frames_ctx)){
        av_buffer_unref(filter_graph_des->main_src_hw_frames_ctx);
        av_log(NULL,AV_LOG_INFO,"free main_src_hw_frames_ctx \n");
      }





      //if(afilter_graph)
      avfilter_free(*abuffersrc_ctx);
      av_log(NULL,AV_LOG_INFO,"free abuffersrc_ctx \n");
      avfilter_free(*abuffersink_ctx);
      av_log(NULL,AV_LOG_INFO,"free abuffersink_ctx \n");

      avfilter_graph_free(afilter_graph);
      av_log(NULL,AV_LOG_INFO,"free filter_graph \n");
      if(filter_graph_des->ass) 
        av_free(filter_graph_des->ass);

      if(filter_graph_des->overlay_ctx)
        av_free(filter_graph_des->overlay_ctx);

      if(filter_graph_des->subtitle_path)
        av_free(filter_graph_des->subtitle_path);
      if(filter_graph_des)
        av_free(filter_graph_des);
      av_log(NULL,AV_LOG_INFO,"free filter_graph_des \n");
      //av_freep只能用于指向指针的指针,因为还需要对指针赋NULL，否则找不到地址

      av_freep(input_streams);
      av_freep(output_streams);
      if (audio_thread_arg) {
        av_free(audio_thread_arg);
        audio_thread_arg = NULL;
      }


      //if (ret < 0 && ret != AVERROR_EOF) {
      //   fprintf(stderr, "Error occurred: %s\n", av_err2str(ret));
      //  return ret;
      //}

      return 0;

    }


 
/* 把滤镜输出的帧等比缩放并加黑边到编码器尺寸（目标分辨率在服务端 resolution 指定）。
 * 不改变源帧：*out 返回新帧，无需缩放时 *out 为 NULL。 */
static int fit_frame_to_encoder(AVFrame *src, const AVCodecContext *enc, AVFrame **out)
{
    *out = NULL;
    if (!enc || enc->width <= 0 || enc->height <= 0) return 0;
    if (src->width == enc->width && src->height == enc->height) return 0;

    int tw = enc->width, th = enc->height;
    double ar = (double)src->width / (double)src->height;
    int dw = tw, dh = (int)(tw / ar + 0.5);
    if (dh > th) { dh = th; dw = (int)(th * ar + 0.5); }
    dw -= dw % 2; dh -= dh % 2;
    if (dw < 2 || dh < 2) return 0;

    struct SwsContext *sws = sws_getContext(src->width, src->height, src->format,
                                            dw, dh, enc->pix_fmt,
                                            SWS_BICUBIC, NULL, NULL, NULL);
    if (!sws) return AVERROR(EINVAL);

    AVFrame *dst = av_frame_alloc();
    dst->format = enc->pix_fmt;
    dst->width = tw;
    dst->height = th;
    if (av_frame_get_buffer(dst, 32) < 0) { sws_freeContext(sws); av_frame_free(&dst); return AVERROR(ENOMEM); }
    av_frame_copy_props(dst, src);

    /* 黑边：有限范围 YUV 用 Y=16 / UV=128，其它格式清零 */
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(dst->format);
    int is_yuv = desc && (desc->flags & AV_PIX_FMT_FLAG_PLANAR) && (dst->format == AV_PIX_FMT_YUV420P ||
                  dst->format == AV_PIX_FMT_YUV420P10LE || dst->format == AV_PIX_FMT_YUV444P);
    int nplanes = is_yuv ? 3 : 2;
    for (int i = 0; i < nplanes && dst->data[i]; i++) {
        int ph = (i == 0) ? th : ((dst->format == AV_PIX_FMT_NV12) ? th / 2 : th / 2);
        uint8_t v = (i == 0) ? (is_yuv ? 16 : 0) : (is_yuv ? 128 : 0);
        int rowbytes = (i == 0) ? dst->linesize[i] : ((dst->format == AV_PIX_FMT_NV12) ? dst->linesize[i] : dst->linesize[i]);
        memset(dst->data[i], v, (size_t)rowbytes * ph);
    }

    /* 缩放到目标帧中央：按平面偏移写入（色度按 1/2 采样） */
    int ox = ((tw - dw) / 2) & ~1, oy = ((th - dh) / 2) & ~1;
    uint8_t *dp[4] = {0};
    int ds[4] = {0};
    for (int i = 0; i < nplanes && dst->data[i]; i++) {
        int sub = (i == 0) ? 1 : 2;
        dp[i] = dst->data[i] + (size_t)(oy / sub) * dst->linesize[i] + (size_t)(ox / sub) *
                (1 + (dst->format == AV_PIX_FMT_NV12 ? 1 : 0));
        ds[i] = dst->linesize[i];
    }
    int rc = sws_scale(sws, (const uint8_t * const *)src->data, src->linesize, 0, src->height, dp, ds);
    sws_freeContext(sws);
    if (rc <= 0) { av_frame_free(&dst); return AVERROR(EINVAL); }

    *out = dst;
    return 0;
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

          av_log(NULL,AV_LOG_INFO,"video pkt receive from queue :%"PRId64" %d \n",pkt->dts,pkt);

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
            fprintf(stderr, "Error sending a packet for decoding %d \n",ret);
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
              av_log(NULL, "Error during decoding %d \n ",ret);
              av_frame_unref(frame);
              //printf("3 \n");
              break ;
            }

            printf("dec_frame1-2:pts:%"PRId64" dts:%"PRId64" duration:%d base_time:{%d %d} \n",frame->pts,pkt->pts,pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den);

            s_frame_pts=frame->pts;
//frame->pict_type=AV_PICTURE_TYPE_;

            //printf("frame_pict_type:%d \n", pkt->flags);

            /* 热切换 Logo：新 Logo 尺寸可能变化，必须在下一帧送入滤镜前释放并重建滤镜图；
             * 视频编码器/输出/RTSP 会话保持不变。 */
            if (__atomic_load_n(&filter_graph_des->logo_rebuild_req, __ATOMIC_ACQUIRE)) {
              __atomic_store_n(&filter_graph_des->logo_rebuild_req, 0, __ATOMIC_RELEASE);
              if (*filter_graph) {
                avfilter_graph_free(filter_graph);
                *mainsrc_ctx = NULL;
                *logo_ctx = NULL;
                *subtitle_ctx = NULL;
                *resultsink_ctx = NULL;
                filter_graph_des->sub_buf_w = 0;
                filter_graph_des->sub_buf_h = 0;
                av_log(NULL, AV_LOG_INFO, "hot_switch: video filter graph rebuilt for logo switch\n");
              }
            }

            //处理视频滤镜 
            //这两个变量在本文里没有用的，只是要传进去。
            AVFilterInOut *inputs, *cur, *outputs;

            inputs=av_mallocz(sizeof(*inputs));
            outputs=av_mallocz(sizeof(*outputs));

            AVRational logo_tb = {0};
            AVRational logo_fr = {0};

            AVFrame *logo_frame;//,*subtitle_empty_frame; 
            AVBufferSrcParameters *main_buffersrc_par,*subtitle_buffersrc_par;
            /* CUDA 路径：scale 与 overlay(logo/字幕) 全部交给 CUDA 滤镜在 GPU 上完成 */
            bool gpu_graph = filter_graph_des->if_hw;
            /* 两条路径都使用显式实例名，避免给 CPU 链加滤镜后 Parsed_* 自动编号错位 */
            const char *main_src_name    = "buffer@main_src";
            const char *logo_src_name    = "buffer@logo_src";
            const char *sub_src_name     = "buffer@sub_src";
            const char *result_sink_name = "buffersink@out";
            logo_frame=__atomic_load_n(filter_graph_des->logo_frame, __ATOMIC_ACQUIRE);
            if(  *filter_graph==NULL ){
              AVFilterGraph *filter_graph_point;

              AVFilterContext *mainsrc_ctx_point,*subtitle_ctx_point,*logo_ctx_point,*resultsink_ctx_point ;
              //初始化滤镜容器
              filter_graph_point = avfilter_graph_alloc();

              *filter_graph=filter_graph_point;
              if (!filter_graph) {
                printf("Error: allocate filter graph failed\n");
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

              if (gpu_graph) {
                /* 与 c-ffmpeg-bak 一致：main 用 scale_cuda 缩放到编码尺寸，
                 * logo / 字幕只做 hwupload_cuda（不 scale、不改像素格式，避免 PGS 位图被拉伸变形），
                 * 结果再经 scale_cuda 统一成 yuv420p 送编码器。 */
                if (frame->format == AV_PIX_FMT_CUDA) {
                  av_bprintf(&args,
                      "buffer@main_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[main_buffer];"
                      "[main_buffer]scale_cuda@main_scale=%d:%d:format=yuv420p[main];"
                      "buffer@logo_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[logo_buffer];"
                      "[logo_buffer]hwupload_cuda@logo_up[logo];"
                      "buffer@sub_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[subtitle_buffer];"
                      "[subtitle_buffer]hwupload_cuda@sub_up[subtitle];"
                      "[main][logo]overlay_cuda@ov_logo=x=W-w:y=H-h-%d[main_logo];"
                      "[main_logo][subtitle]overlay_cuda@ov_sub=x=(W-w)/2:y=H-h[result];"
                      "[result]scale_cuda@out_fmt=format=yuv420p[result_2];"
                      "[result_2]buffersink@out",
                      dec_ctx->width, dec_ctx->height, frame->format, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,
                      (*enc_ctx)->width,(*enc_ctx)->height,
                      logo_frame->width,logo_frame->height,AV_PIX_FMT_RGBA,tb.num,tb.den,sar.num, sar.den,fr.num,fr.den,
                      (*enc_ctx)->width, (*enc_ctx)->height,AV_PIX_FMT_YUVA420P, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,
                      ENCODE_ALIGN_BITS);
                } else {
                  /* 软解回退：软件帧先 hwupload 到 GPU，再 scale_cuda */
                  av_bprintf(&args,
                      "buffer@main_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[main_buffer];"
                      "[main_buffer]hwupload_cuda@main_up,scale_cuda@main_scale=%d:%d:format=yuv420p[main];"
                      "buffer@logo_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[logo_buffer];"
                      "[logo_buffer]hwupload_cuda@logo_up[logo];"
                      "buffer@sub_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[subtitle_buffer];"
                      "[subtitle_buffer]hwupload_cuda@sub_up[subtitle];"
                      "[main][logo]overlay_cuda@ov_logo=x=W-w:y=H-h-%d[main_logo];"
                      "[main_logo][subtitle]overlay_cuda@ov_sub=x=(W-w)/2:y=H-h[result];"
                      "[result]scale_cuda@out_fmt=format=yuv420p[result_2];"
                      "[result_2]buffersink@out",
                      dec_ctx->width, dec_ctx->height, frame->format, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,
                      (*enc_ctx)->width,(*enc_ctx)->height,
                      logo_frame->width,logo_frame->height,AV_PIX_FMT_RGBA,tb.num,tb.den,sar.num, sar.den,fr.num,fr.den,
                      (*enc_ctx)->width, (*enc_ctx)->height,AV_PIX_FMT_YUVA420P, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,
                      ENCODE_ALIGN_BITS);
                }
              } else {

                /* CPU 路径：主画面先缩放到目标像素（等比 + 黑边），再叠加 logo / 字幕，
                 * 这样字幕帧（按 enc 尺寸渲染）与 logo 的坐标都落在目标画布上，不会错位。 */
                av_bprintf(&args,
                    "buffer@main_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[main_buffer];"
                    "[main_buffer]scale@main_scale=%d:%d:force_original_aspect_ratio=decrease,"
                    "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black,format@main_fmt=yuv420p[main];"
                    "buffer@logo_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[logo];"
                    "buffer@sub_src=video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d[subtitle];"
                    "[main][logo]overlay=x=W-w:y=H-h-%d[main_logo];"
                    "[main_logo][subtitle]overlay=x=(W-w)/2:y=H-h[result];"
                    "[result]buffersink@out",
                    dec_ctx->width, dec_ctx->height,frame->format, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,
                    (*enc_ctx)->width, (*enc_ctx)->height, (*enc_ctx)->width, (*enc_ctx)->height,
                    logo_frame->width,logo_frame->height,AV_PIX_FMT_RGBA,tb.num,tb.den,sar.num, sar.den,fr.num,fr.den,
                    (*enc_ctx)->width, (*enc_ctx)->height,AV_PIX_FMT_YUVA420P, tb.num,tb.den,sar.num, sar.den,fr.num, fr.den,ENCODE_ALIGN_BITS);
              }


              ret = avfilter_graph_parse2(filter_graph_point, args.str, &inputs, &outputs);
              //printf("@@@@@@@@@@@@@@@@@@@@@@@235\n" );
              if (ret < 0) {
                printf("Cannot parse2 graph\n");
                return ret;
              }
              //printf("##########################1213########################\n");
              main_buffersrc_par=av_buffersrc_parameters_alloc();
              memset(main_buffersrc_par,0,sizeof(*main_buffersrc_par));
              if (gpu_graph && frame->format == AV_PIX_FMT_CUDA) {
                /* 硬解帧是 CUDA 硬件帧，buffer 源必须带上 hw_frames_ctx，
                 * 否则下游 scale_cuda/overlay_cuda 取不到 AVHWFramesContext。 */
                main_buffersrc_par->format = AV_PIX_FMT_CUDA;
                if (frame->hw_frames_ctx)
                  main_buffersrc_par->hw_frames_ctx = av_buffer_ref(frame->hw_frames_ctx);
              }

              //main_buffersrc_par->format=AV_PIX_FMT_UDA;
              //main_buffersrc_par->hw_frames_ctx=av_buffer_ref(frame->hw_frames_ctx);


              //filter_graph_des->main_src_hw_frames_ctx=&main_buffersrc_par->hw_frames_ctx;

              //根据 名字 找到 AVFilterContext
              mainsrc_ctx_point = avfilter_graph_get_filter(filter_graph_point, main_src_name);



              av_buffersrc_parameters_set(mainsrc_ctx_point,main_buffersrc_par);

              *mainsrc_ctx=mainsrc_ctx_point;





              logo_ctx_point = avfilter_graph_get_filter(filter_graph_point, logo_src_name);
              *logo_ctx=logo_ctx_point;
              subtitle_ctx_point = avfilter_graph_get_filter(filter_graph_point, sub_src_name);
              *subtitle_ctx=subtitle_ctx_point;
              resultsink_ctx_point = avfilter_graph_get_filter(filter_graph_point, result_sink_name);

              if (!mainsrc_ctx_point || !logo_ctx_point || !subtitle_ctx_point || !resultsink_ctx_point) {
                printf("Cannot find filter instances: main=%p logo=%p sub=%p sink=%p\n",
                       (void *)mainsrc_ctx_point, (void *)logo_ctx_point,
                       (void *)subtitle_ctx_point, (void *)resultsink_ctx_point);
                return -1;
              }

              *resultsink_ctx=resultsink_ctx_point;

              /* CUDA 路径：hwupload_cuda 需要 hw_device_ctx；优先复用解码器的 CUDA 设备，
               * 保证滤镜与 nvenc 在同一个 CUDA context 里。 */
              if (gpu_graph) {
                AVBufferRef *dev_ref = NULL;
                if (dec_ctx->hw_device_ctx) {
                  dev_ref = av_buffer_ref(dec_ctx->hw_device_ctx);
                } else if (av_hwdevice_ctx_create(&dev_ref, AV_HWDEVICE_TYPE_CUDA, NULL, NULL, 0) < 0) {
                  av_log(NULL, AV_LOG_ERROR, "Cannot create CUDA device for filter graph\n");
                  dev_ref = NULL;
                }
                if (dev_ref) {
                  for (unsigned fi = 0; fi < filter_graph_point->nb_filters; fi++) {
                    av_buffer_unref(&filter_graph_point->filters[fi]->hw_device_ctx);
                    filter_graph_point->filters[fi]->hw_device_ctx = av_buffer_ref(dev_ref);
                  }
                  av_buffer_unref(&dev_ref);
                }
              }

              //正式打开滤镜
              ret = avfilter_graph_config(filter_graph_point, fmt_ctx);

              if (ret < 0) {
                printf("Cannot configure graph\n");
                return ret;
              }


              avfilter_inout_free(&inputs);
              avfilter_inout_free(&outputs);



              /*处理外挂ass,srt 字幕
               *
               * 初始化AssContext*/
              if (filter_graph_des->sub_lock_init)
                pthread_mutex_lock(&filter_graph_des->sub_lock);

              if (filter_graph_des->subtitle_path!=NULL&&strcmp(filter_graph_des->subtitle_path,"")>0&&filter_graph_des->ass==NULL){

                filter_graph_des->ass = (AssContext *)av_mallocz(sizeof(AssContext));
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
                if(endWith(filter_graph_des->ass->filename,LAOFMC_SUB_FILE_ASS_SUFFIX)){
                  //printf("@@@@@@@@@@@@@@@@@@@@@@@2345 %s %s \n",filter_graph_des->ass->filename,LAOFMC_SUB_FILE_ASS_SUFFIX);
                  init_ass(filter_graph_des->ass);


                }else{
                  //printf("@@@@@@@@@@@@@@@@@@@@@@@234 %d %d \n",12,23);

                  init_subtitles(filter_graph_des->ass);

                }
              } else if (filter_graph_des->subtitle_stream_index>=0&&!(filter_graph_des->sub_frame)&&filter_graph_des->subtitle_path&&strcmp(filter_graph_des->subtitle_path,"")==0){
                /* 正常情况下已在主循环前初始化；这里兜底（例如外部字幕为空但流内有字幕轨） */
                init_dynamic_subtitle_ass(filter_graph_des, (*enc_ctx)->width, (*enc_ctx)->height);
              }
              if (filter_graph_des->sub_lock_init)
                pthread_mutex_unlock(&filter_graph_des->sub_lock);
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
                  printf("Error: fill new logo frame failed:%d \n",ret);

                }
                ret=av_frame_copy_props(new_logo_frame, logo_frame);
                ret=av_frame_copy(new_logo_frame, logo_frame);
                if (ret<0){
                  printf("Error: copy logo frame failed:%d \n",ret);

                }
                new_logo_frame->pts=s_frame_pts;//frame的pts为0,需要设置为frame的pts
                if (filter_graph_des->if_fade ){

                  handle_logo_fade(new_logo_frame,filter_graph_des->duration_frames,filter_graph_des->interval_frames,filter_graph_des->present_frames);


                }


                if(getenv("PGSDBG")){
                  static int dbg_cnt=0;
                  if((++dbg_cnt % 240)==1)
                    fprintf(stderr,"PGSDBG branch ass=%p sub=%p st_idx=%d\n",(void*)filter_graph_des->ass,(void*)filter_graph_des->sub_frame,filter_graph_des->subtitle_stream_index);
                }
                //处理text字幕
                //if (filter_graph_des->subtitle_path!=NULL&&strcmp(filter_graph_des->subtitle_path,"")>0&&filter_graph_des->ass!=NULL){
                if (filter_graph_des->sub_lock_init)
                  pthread_mutex_lock(&filter_graph_des->sub_lock);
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
                    /* 有字幕 -> 无字幕：先释放这条字幕独占的帧，再换回共享空帧 */
                    if(*(filter_graph_des->subtitle_frame)!=*(filter_graph_des->subtitle_empty_frame))
                      av_frame_free(filter_graph_des->subtitle_frame);
                    *(filter_graph_des->subtitle_frame)=*(filter_graph_des->subtitle_empty_frame);
                  }else{

                  }
                }else if(filter_graph_des->sub_frame){

                  bool if_empty_subtitle=*(filter_graph_des->subtitle_frame)==*(filter_graph_des->subtitle_empty_frame)?true:false;
                  /* handle_pgs_sub 内部用 (*frame)->pts 换算 time_ns 与 sub_frame->pts 比较，
                   * 这里必须先给当前字幕帧（含共享空帧）打上本帧时间，否则 pts=NOPTS 会让
                   * time_ns 变成 INT64_MIN，字幕永远判为“不该显示”。 */
                  (*(filter_graph_des->subtitle_frame))->pts=s_frame_pts;
                  handle_pgs_sub(filter_graph_des->subtitle_frame,filter_graph_des->sub_frame,s_frame_pts, dec_ctx->time_base,&if_empty_subtitle);

                  if(if_empty_subtitle){
                    //printf("iiiiiiiiiiiii3 %d %d \n",sub_frame->is_display,sub_frame->pts);
                    *(filter_graph_des->subtitle_frame)=*(filter_graph_des->subtitle_empty_frame);
                    //printf("iiiiiiiiiiiii3 %d %d \n",(*(filter_graph_des->subtitle_frame))->width,(*(filter_graph_des->subtitle_frame))->height);
                  }else{

                  }


                } 
                /* 与 bak 一致：位图字幕直接用小图 overlay（不做整幅画布）；
                 * 没有字幕就送共享的固定空白小图 subtitle_empty_frame(10x10)，
                 * 每帧按当前帧尺寸重置 buffer 源，overlay 的 x=(W-w)/2:y=H-h-40 自动归位。 */
                AVFrame *sub_out = *(filter_graph_des->subtitle_frame);
                bool sub_is_empty = (sub_out == *(filter_graph_des->subtitle_empty_frame));
                sub_out->pts = s_frame_pts;
                subtitle_buffersrc_par=av_buffersrc_parameters_alloc();
                subtitle_buffersrc_par->width=sub_out->width;
                subtitle_buffersrc_par->height=sub_out->height;
                subtitle_buffersrc_par->format=AV_PIX_FMT_YUVA420P;
                av_buffersrc_parameters_set(*subtitle_ctx,subtitle_buffersrc_par);
                av_freep(&subtitle_buffersrc_par);

                ret = av_buffersrc_add_frame_flags(*subtitle_ctx, sub_out,AV_BUFFERSRC_FLAG_KEEP_REF);
                if (filter_graph_des->sub_lock_init)
                  pthread_mutex_unlock(&filter_graph_des->sub_lock);
                if(getenv("PGSDBG"))
                  fprintf(stderr,"PGSDBG add empty=%d frame=%dx%d ret=%d\n",sub_is_empty,sub_out->width,sub_out->height,ret);


                if(ret < 0){
                  av_log(NULL,"Error: av_buffersrc_add_frame failed\n",NULL);
                  av_frame_unref(frame);
                  logo_frame=NULL;
                  av_packet_unref(pkt);
                  av_packet_unref(out_pkt);

                }
                //printf("add subtile frame pts:%d %d \n", *(filter_graph_des->subtitle_frame),*(filter_graph_des->subtitle_empty_frame));
                //printf("ttttttttttttt %d \n",*logo_ctx);
                ret = av_buffersrc_add_frame(*logo_ctx, new_logo_frame);


                if(ret < 0){
                  av_log(NULL,"Error: av_buffersrc_add_frame failed\n",NULL);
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
                av_log(NULL,"Error: av_buffersrc_add_frame failed\n",NULL);
                //return ret;
              }
              //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&3 \n");
              av_frame_unref(frame);
              printf("a add %d %d \n",(*(filter_graph_des->subtitle_frame)),filter_graph_des->subtitle_frame);
              //free(subtitle_buffersrc_par);

              while(1){
                ret = av_buffersink_get_frame(*resultsink_ctx, frame);

                if( ret == AVERROR_EOF ){
                  //没有更多的 AVFrame
                  av_log(NULL,"no more avframe output \n",NULL);
                  break;
                }else if( ret == AVERROR(EAGAIN) ){
                  //需要输入更多的 AVFrame
                  av_log(NULL,"need more avframe input \n",NULL);
                  av_frame_unref(frame);
                  av_packet_unref(pkt);
                  av_packet_unref(out_pkt);
                  break;
                  //return ret;
                }

                printf("a2 add %d %d \n",(*(filter_graph_des->subtitle_frame)),filter_graph_des->subtitle_frame);
                break; 
              }
              //break;
              }
              int ret_enc;

              /* 目标分辨率（1080p/2160p）在这里统一落地：等比缩放 + 黑边补齐，
               * 保证送到编码器的帧尺寸与 enc_ctx 一致（滤镜链输出的可能仍是源尺寸）。 */
              AVFrame *fit = NULL;
              fit_frame_to_encoder(frame, *enc_ctx, &fit);

              //printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&4 %d \n",ret_enc);
              ret_enc = avcodec_send_frame(*enc_ctx, fit ? fit : frame);
              if (fit) av_frame_free(&fit);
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
                  /* nvenc 若仍给出负 dts，直接用 pts 顶上，避免 ts 里 DTS 回绕导致音画错位。 */
                  if (filter_graph_des->if_hw && out_pkt->dts < 0)
                    out_pkt->dts = out_pkt->pts;
                  {
                    static int vdbg = 0;
                    if ((vdbg++ % 24) == 0)
                      av_log(NULL, AV_LOG_INFO, "[vout] n=%d pts=%"PRId64" dts=%"PRId64" out_tb=%d/%d\n",
                             vdbg, out_pkt->pts, out_pkt->dts,
                             output_streams[stream_mapping[pkt->stream_index]]->st->time_base.num,
                             output_streams[stream_mapping[pkt->stream_index]]->st->time_base.den);
                  }
                  ///out_pkt->duration-=1;

                  //为了避免encodec后的packet的dts出现与上一帧重复的情况，对于当前帧小于或者等于上一帧,用上一帧加一替代。
                  if(output_streams[stream_mapping[pkt->stream_index]]->current_dts>=out_pkt->dts){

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

    int all_subtitle_logo_native_video_codec_thread_func3(HandleVideoThreadArg *arg ){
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

          av_log(NULL,AV_LOG_INFO,"video pkt receive from queue :%"PRId64" %d \n",pkt->dts,pkt);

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
            fprintf(stderr, "Error sending a packet for decoding %d \n",ret);
            return 1;
          } 

          while (ret >= 0) {
            ret = avcodec_receive_frame(dec_ctx, frame);
            //printf("dec_frame_video:pkt_pts:%"PRId64" pkt_dts:%"PRId64" duration:%d base_time:{%d %d} frame_pts:%"PRId64"  pic_type:%f frame_rate:%d \n",pkt->pts,pkt->dts,pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den,frame->pts,av_q2d(dec_ctx->framerate));
            if (ret == AVERROR(EAGAIN)) {

              av_frame_unref(frame);
              av_packet_unref(pkt);
              printf("1 \n");
              // return ret;
              //
              continue;

            }else if( ret == AVERROR_EOF){
              printf("2 \n");
              break;
            }else if (ret < 0) {
              av_log(NULL, "Error during decoding %d \n ",ret);
              av_frame_unref(frame);
              printf("3 \n");
              break ;
            }

            printf("dec_frame1-2:pts:%"PRId64" dts:%"PRId64" duration:%d base_time:{%d %d} \n",frame->pts,pkt->pts,pkt->duration,input_streams[0]->st->time_base.num,input_streams[0]->st->time_base.den);

            s_frame_pts=frame->pts;
//frame->pict_type=AV_PICTURE_TYPE_;

                       int ret_enc;

              printf("&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&&4 %d \n",ret_enc);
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


                                 av_packet_rescale_ts(out_pkt,(*enc_ctx)->time_base,output_streams[stream_mapping[pkt->stream_index]]->st->time_base);
                  ///out_pkt->duration-=1;

                  //为了避免encodec后的packet的dts出现与上一帧重复的情况，对于当前帧小于或者等于上一帧,用上一帧加一替代。
               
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




