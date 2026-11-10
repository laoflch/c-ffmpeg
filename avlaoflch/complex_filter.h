
/*
*/

#ifndef COMPLEX_FILTER_LAOFLCH_H
#define COMPLEX_FILTER_LAOFLCH_H

#include <ass/ass.h>

#include <libavutil/timestamp.h>
#include <libavutil/fifo.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>//必须引入，否则返回值int64_t无效，默认返回int,则会出现负值情况
#include <libavutil/audio_fifo.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libswresample/swresample.h>
#include "drawutils.h"
#include "subtitle.h"

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

//#include "complex_filter.h"
#define GROW_ARRAY(array, nb_elems)\
    array = grow_array(array, sizeof(*array), &nb_elems, nb_elems + 1)

typedef struct AssContext {
    const AVClass *class;
    ASS_Library  *library;
    ASS_Renderer *renderer;
    ASS_Track    *track;
    char *filename;
    char *fontsdir;
    char *charenc;
    char *force_style;
    int stream_index;
    int alpha;
    uint8_t rgba_map[4];
    int     pix_step[4];       ///< steps per pixel for each plane of the main output
    int original_w, original_h;
    int shaping;
    //AVFrame *empty_layout_frame;  
    //AVFrame *empty_layout_frame_little;  
    FFDrawContext draw;
} AssContext;



typedef struct BufferSourceContext {
    const AVClass    *class;
    AVFifoBuffer     *fifo;
    AVRational        time_base;     ///< time_base to set in the output link
    AVRational        frame_rate;    ///< frame_rate to set in the output link
    unsigned          nb_failed_requests;
    unsigned          warning_limit;

    /* video only */
    int               w, h;
    enum AVPixelFormat  pix_fmt;
    AVRational        pixel_aspect;
    char              *sws_param;

    AVBufferRef *hw_frames_ctx;

    /* audio only */
    int sample_rate;
    enum AVSampleFormat sample_fmt;
    int channels;
    uint64_t channel_layout;
    char    *channel_layout_str;

    int got_format_from_params;
    int eof;
} BufferSourceContext;

enum HWAccelID {
    HWACCEL_NONE = 0,
    HWACCEL_AUTO,
    HWACCEL_GENERIC,
    HWACCEL_VIDEOTOOLBOX,
    HWACCEL_QSV,
};

typedef struct InputFilter {
    AVFilterContext    *filter;
    struct InputStream *ist;
    struct FilterGraph *graph;
    uint8_t            *name;
    enum AVMediaType    type;   // AVMEDIA_TYPE_SUBTITLE for sub2video

    AVFifoBuffer *frame_queue;

    // parameters configured for this input
    int format;

    int width, height;
    AVRational sample_aspect_ratio;

    int sample_rate;
    int channels;
    uint64_t channel_layout;

    AVBufferRef *hw_frames_ctx;

    int eof;
} InputFilter;

typedef struct OutputFilter {
    AVFilterContext     *filter;
    struct OutputStream *ost;
    struct FilterGraph  *graph;
    uint8_t             *name;

    /* temporary storage until stream maps are processed */
    AVFilterInOut       *out_tmp;
    enum AVMediaType     type;

    /* desired output stream properties */
    int width, height;
    AVRational frame_rate;
    int format;
    int sample_rate;
    uint64_t channel_layout;

    // those are only set if no format is specified and the encoder gives us multiple options
    int *formats;
    uint64_t *channel_layouts;
    int *sample_rates;
} OutputFilter;

typedef struct FilterGraph {
    int            index;
    const char    *graph_desc;

    AVFrame **logo_frame;
    AVFrame **subtitle_frame;
    AVFrame **subtitle_empty_frame;
    AVBufferRef **main_src_hw_frames_ctx;

    AVFilterGraph *graph;
    int reconfiguration;

    char *subtitle_path;
    char *subtitle_charenc;//字幕文件编码格式，如：UTF-8,GBK
    int64_t subtitle_time_offset;
    AssContext *ass;
    OverlayContext *overlay_ctx;
    SubtitleFrame *sub_frame;
    //enum SubtitleType sub_type;
    int subtitle_stream_index;

    //AVFifoBuffer *packet_queue;

    //int64_t encode_delay;
    //int64_t encode_start;

    AVCodecContext *subtitle_dec_ctx;
    bool if_hw;

    bool if_fade;

    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;
    //uint64_t hide_frames; 

    uint64_t current_frame_pts;

    InputFilter   **inputs;
    int          nb_inputs;
    OutputFilter **outputs;
    int         nb_outputs;
} FilterGraph;

typedef struct InputStream {
    int file_index;
    AVStream *st;
    int discard;             /* true if stream data should be discarded */
    int user_set_discard;
    int decoding_needed;     /* non zero if the packets must be decoded in 'raw_fifo', see DECODING_FOR_* */
#define DECODING_FOR_OST    1
#define DECODING_FOR_FILTER 2

    AVCodecContext *dec_ctx;
    const AVCodec *dec;
    AVFrame *decoded_frame;
    AVFrame *filter_frame; /* a ref of decoded_frame, to be sent to filters */
    AVPacket *pkt;
    int64_t seek_offset;
    int64_t       start;     /* time when read started */
    /* predicted dts of the next packet read for this stream or (when there are
     * several frames in a packet) of the next frame in current packet (in AV_TIME_BASE units) */
    int64_t       next_dts;
    int64_t       dts;       ///< dts of the last packet read for this stream (in AV_TIME_BASE units)

    int64_t       next_pts;  ///< synthetic pts for the next decode frame (in AV_TIME_BASE units)
    int64_t       pts;       ///< current pts of the decoded frame  (in AV_TIME_BASE units)
    int64_t       start_pts;
    int64_t       start_dts;
    int64_t       start_time;
    int64_t       current_pts;
    //double           current_delay_duration;
    int64_t       origin_stream_pts;
    int64_t       origin_stream_dts;
    int           wrap_correction_done;

    int64_t filter_in_rescale_delta_last;

    int64_t min_pts; /* pts with the smallest value in a current stream */
    int64_t max_pts; /* pts with the higher value in a current stream */

    // when forcing constant input framerate through -r,
    // this contains the pts that will be given to the next decoded frame
    int64_t cfr_next_pts;

    int64_t nb_samples; /* number of samples in the last decoded audio frame before looping */

    double ts_scale;
    int saw_first_ts;
    AVDictionary *decoder_opts;
    AVRational framerate;               /* framerate forced with -r */
    int top_field_first;
    int guess_layout_max;
    AVFifoBuffer *unencode_packet_queue;

    int autorotate;

    int fix_sub_duration;
    struct { /* previous decoded subtitle and related variables */
        int got_output;
        int ret;
        AVSubtitle subtitle;
    } prev_sub;

    struct sub2video {
        int64_t last_pts;
        int64_t end_pts;
        AVFifoBuffer *sub_queue;    ///< queue of AVSubtitle* before filter init
        AVFrame *frame;
        int w, h;
        unsigned int initialize; ///< marks if sub2video_update should force an initialization
    } sub2video;

    int dr1;

    /* decoded data from this stream goes into all those filters
     * currently video and audio only */
    InputFilter **filters;
    int        nb_filters;

    int reinit_filters;

    /* hwaccel options */
    enum HWAccelID hwaccel_id;
    enum AVHWDeviceType hwaccel_device_type;
    char  *hwaccel_device;
    enum AVPixelFormat hwaccel_output_format;

    /* hwaccel context */
    void  *hwaccel_ctx;
    void (*hwaccel_uninit)(AVCodecContext *s);
    int  (*hwaccel_get_buffer)(AVCodecContext *s, AVFrame *frame, int flags);
    int  (*hwaccel_retrieve_data)(AVCodecContext *s, AVFrame *frame);
    enum AVPixelFormat hwaccel_pix_fmt;
    enum AVPixelFormat hwaccel_retrieved_pix_fmt;
    AVBufferRef *hw_frames_ctx;

    /* stats */
    // combined size of all the packets read
    uint64_t data_size;
    /* number of packets successfully read for this stream */
    uint64_t nb_packets;
    // number of frames/samples retrieved from the decoder
    uint64_t frames_decoded;
    uint64_t samples_decoded;

    int64_t *dts_buffer;
    int nb_dts_buffer;

    int got_output;
} InputStream;


typedef struct OutputStream {
    int file_index;          /* file index */
    int index;               /* stream index in the output file */
    int source_index;        /* InputStream index */
    AVStream *st;            /* stream in the output file */
    int encoding_needed;     /* true if encoding needed for this stream */
    int frame_number;
    /* input pts and corresponding output pts
       for A/V sync */
    struct InputStream *sync_ist; /* input stream to sync against */
    int64_t sync_opts;       /* output frame counter, could be changed to some true timestamp */ // FIXME look at frame_number
    /* pts of the first frame encoded for this stream, used for limiting
     * recording time */
    int64_t first_pts;
    /* dts of the last packet sent to the muxer */
    int64_t last_mux_dts;
    // the timebase of the packets sent to the muxer
    AVRational mux_timebase;
    AVRational enc_timebase;

    int                    nb_bitstream_filters;
    //AVBSFContext            **bsf_ctx;

    AVCodecContext *enc_ctx;
    AVCodecParameters *ref_par; /* associated input codec parameters with encoders options applied */
    AVCodec *enc;
    int64_t max_frames;
    AVFrame *filtered_frame;
    AVFrame *last_frame;
    int last_dropped;
    int last_nb0_frames[3];

    void  *hwaccel_ctx;

    /* video only */
    AVRational frame_rate;
    int is_cfr;
    int force_fps;
    int top_field_first;
    int rotate_overridden;
    double rotate_override_value;

    AVRational frame_aspect_ratio;

    /* forced key frames */
    int64_t forced_kf_ref_pts;
    int64_t *forced_kf_pts;
    int forced_kf_count;
    int forced_kf_index;
    char *forced_keyframes;
//    AVExpr *forced_keyframes_pexpr;
 //   double forced_keyframes_expr_const_values[FKF_NB];

    /* audio only */
    int *audio_channels_map;             /* list of the channels id to pick from the source stream */
    int audio_channels_mapped;           /* number of channels in audio_channels_map */

    char *logfile_prefix;
    FILE *logfile;

    OutputFilter *filter;
    char *avfilter;
    char *filters;         ///< filtergraph associated to the -filter option
    char *filters_script;  ///< filtergraph script associated to the -filter_script option

    AVDictionary *encoder_opts;
    AVDictionary *sws_dict;
    AVDictionary *swr_opts;
    AVDictionary *resample_opts;
    char *apad;
    //OSTFinished finished;        /* no more packets should be written for this stream */
    int unavailable;                     /* true if the steram is unavailable (possibly temporarily) */
    int stream_copy;

    // init_output_stream() has been called for this stream
    // The encoder and the bitstream filters have been initialized and the stream
    // parameters are set in the AVStream.
    int initialized;

    int inputs_done;

    const char *attachment_filename;
    int copy_initial_nonkeyframes;
    int copy_prior_start;
    char *disposition;

    int keep_pix_fmt;

    /* stats */
    // combined size of all the packets written
    uint64_t data_size;
    // number of packets send to the muxer
    uint64_t packets_written;
    // number of frames/samples sent to the encoder
    uint64_t frames_encoded;
    uint64_t samples_encoded;

    /* packet quality factor */
    int quality;

    int max_muxing_queue_size;

    /* the packets are buffered here until the muxer is ready to be initialized */
    AVFifoBuffer *muxing_queue;

    /* packet picture type */
    int pict_type;
    //AVPacket *pkt;
    /* frame encode sum of squared error values */
    int64_t error[4];

    AVAudioFifo *audio_fifo;

    int64_t current_dts;
    int64_t min_pts_dts;
    int64_t start_frame_pts;
} OutputStream;

typedef struct Fade2Context {
    const AVClass *class;
    int type;
    int factor, fade_per_frame;
    int start_frame, nb_frames;
    int hsub, vsub, bpp;
    unsigned int black_level, black_level_scaled;
    uint8_t is_packed_rgb;
    uint8_t rgba_map[4];
    int alpha;
    uint64_t start_time, duration;
    enum {VF_FADE_WAITING=0, VF_FADE_FADING, VF_FADE_DONE} fade_state;
    uint8_t color_rgba[4];  ///< fade color
    int black_fade;         ///< if color_rgba is black
} Fade2Context;

typedef struct TaskHandleProcessControl {
     bool task_cancel; //ffmpeg 运行任务是否取消

     bool task_pause; //ffmpeg 暂停读取输入流

     int64_t subtitle_time_offset; //外挂字幕时间轴偏移,单位毫秒ms

     char *subtitle_charenc;//字幕文件编码格式，如：UTF-8,GBK

     uint8_t current_running_status;//当前输入流处理状态，如：暂停或者运行
     int64_t current_seek_pos_time;//当前seek的时间位置

     int64_t seek_time;//输入流跳跃时间，正值快进，负值后退，时间单位秒(s)



} TaskHandleProcessControl;


typedef struct EncodecParameter {
    
     /*input process info*/
     int64_t bit_rate; 
     //enum  code_id;
     enum AVCodecID video_codec_id;

     int width,height;    
     int vq_min,vq_max;
     int v_gop_size,v_max_b_frames;
     char *v_preset;

     int audio_channels;
     uint64_t audio_channel_layout;
     enum AVCodecID audio_codec_id;
     int aq_min,aq_max;

} EncodecParameter;

typedef struct PushRtspParameter {
    
     char *rtsp_transport;
     char *buffer_size;
     char *max_delay;

     char *timeout;
     char *stimeout;

} PushRtspParameter;


typedef struct TaskHandleProcessInfo {


     /*input process info*/
     int64_t bit_rate; 
     //enum  code_id;
     enum AVCodecID video_codec_id;

     int width,height;    


     int audio_channels;
     uint64_t audio_channel_layout;
     enum AVCodecID audio_codec_id;

     EncodecParameter *encodec_para;

     PushRtspParameter *push_rtsp_para;
      
     TaskHandleProcessControl *control;

     /*result info*/
     int64_t total_duration;
     int64_t pass_duration;

     float handled_rate;

} TaskHandleProcessInfo;





AVFrame* get_frame_from_jpeg_or_png_file2(const char *filename,AVRational *logo_tb,AVRational *logo_fr);

TaskHandleProcessInfo *task_handle_process_info_alloc();
void task_handle_process_info_free(TaskHandleProcessInfo *);

/*static int decode_interrupt_cb(void *ctx)
{

    printf("intrrupt for input steam");
    return 0;

}
*/
extern const AVIOInterruptCB int_cb ;


//void set_video_handle_process_info_code_id(VideoHandleProcessInfo *,int );
//void set_video_handle_process_info_size(int ,int );
//void set_video_handle_process_info_bit_rate(int64_t );

int hw_decoder_init(AVCodecContext *ctx, const enum AVHWDeviceType type);
int set_hwframe_ctx(AVCodecContext *ctx, AVBufferRef *hw_device_ctx);

int simple_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams);

int simple_interleaved_write_frame_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int *stream_mapping,OutputStream **output_streams);

void *grow_array(void *array, int elem_size, int *size, int new_size);

int handle_logo_fade(AVFrame *frame,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames);

av_cold int init(AssContext *ass);
av_cold int init_ass(AssContext *ass);
av_cold int init_subtitles( AssContext *ass );
int config_input(AssContext *ass, int format, int w, int h);

/* 字幕图像合成（定义在 push_stream_cuda_thread.c，两条管线共用） */
int handle_pgs_sub(AVFrame **frame, SubtitleFrame *sub_frame, int64_t pts, AVRational time_base, bool *if_empty_subtitle);
int handle_subtitle2image(AVFrame **frame, int64_t pts, AssContext *ass, AVRational time_base, bool *if_empty_subtitle);
int blend_ass_image(AssContext *ass, AVFrame **frame, ASS_Image *img);
int convert_rgba_to_yuva420p(AVFrame **frame);
int get_all_img_size(image_t **frame, ASS_Image *img);
void blend_pos(image_t **frame, ASS_Image *img, int min_pos_y);

int init_audio_filters(const char *filters_descr,AVFilterContext **buffersink_ctx, AVFilterContext **buffersrc_ctx ,AVFilterGraph **filter_graph_point,AVCodecContext *dec_ctx,AVRational time_base,AVCodecContext *enc_ctx);

OutputStream *new_output_stream(AVFormatContext *oc,  int output_stream_index,bool hw,int codec_type,enum AVCodecID codec_id,OutputStream **output_streams );

/* 调试日志 */
void log_packet(const AVFormatContext *fmt_ctx, const AVPacket *pkt, const char *tag);
void log_packet2(const AVFormatContext *fmt_ctx, const AVPacket *pkt, const char *tag, int64_t start);

/* 时间戳统一处理：输入流起始时间 + 输出帧 PTS 归零 */
void timestamp_init_input_stream(InputStream *ist, AVFormatContext *ic);
void timestamp_normalize_frame(AVFrame *frame, OutputStream *ost, const InputStream *ist);

/* 统一资源释放 */
void free_input_streams(InputStream **input_streams, int count);
void free_output_streams(OutputStream **output_streams, int count);

/* 字幕解码入口（供音视频分线程管线共用） */
int simple_subtitle_codec_func(AVPacket *pkt,SubtitleFrame *subtitle_frame,AVCodecContext *sub_condec_ctx,AVFormatContext *fmt_ctx,int *stream_mapping,InputStream **input_streams,OutputStream **output_streams,AssContext *ass);
av_cold int init_subtitles_dynamic( AssContext *ass, AVCodecContext *dec_ctx);


#endif /*COMPLEX_FILTER_LAOFLCH_H*/
