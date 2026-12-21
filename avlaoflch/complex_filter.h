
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
#include <pthread.h>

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
    int sub_canvas_w;   /* 字幕画布宽度（= 编码输出宽度）：把 libass 的 dst_x 还原成绝对坐标 */
    int sub_canvas_h;   /* 字幕画布高度（= 编码输出高度）：画布下沿贴画面底，overlay y=H-h 即 min_y */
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

    /* 当前已设置到字幕 buffer 源的尺寸：只有字幕位图尺寸变化时才重配，
     * 避免每帧 av_buffersrc_parameters_set 触发滤镜重配（CUDA 上尤其贵）。 */
    int sub_buf_w;
    int sub_buf_h;

    /* 热切换：字幕状态（ass / sub_frame / 解码器）在推流主循环与视频工作线程间共享，
     * 原地切换字幕时必须用该锁保证视频线程不会使用已释放的旧上下文。 */
    pthread_mutex_t sub_lock;
    int sub_lock_init;

    /* 热切换：Logo 原地替换。主循环原子替换 *logo_frame 后置 logo_rebuild_req，
     * 视频线程在当前帧处理前释放旧滤镜图并重建（编码器/RTSP 会话不变）。 */
    volatile int logo_rebuild_req;
    AVFrame *logo_retired[64];
    int logo_retired_count;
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
    bool          rate_anchored; /* 控速基准是否已对齐到首包 pts（热切换续播用） */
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

     /* 热切换续播：>0 时在打开输入后 seek 到该毫秒位置再开始推流。
      * 仅热切换管线使用，普通任务保持 0，行为不变。 */
     int64_t resume_seek_ms;

     /* 热切换：音频原地切换请求（仅 hot_switch 管线使用）。
      * 监督线程写 audio_switch_index 并置 audio_switch_req=1；推流主循环在安全边界
      * 只替换音频解码链，不重建视频/滤镜/RTSP 输出，完成后置 audio_switch_done=1。
      * 若目标音轨与当前输出不兼容，主循环返回非 0，监督线程回退到整代软重建。 */
     volatile int audio_switch_req;
     volatile int audio_switch_index;
     volatile int audio_switch_done;
     volatile int audio_switch_ret;

     /* 热切换：字幕原地切换请求（仅 hot_switch 管线使用）。
      * 保持视频解码/滤镜/编码器和 RTSP 输出会话不变，只替换字幕解码器与渲染上下文，
      * 避免整代重建触发 RTSP 发布会话重启（lal 不会断开已有订阅者，客户端会看到
      * 时间戳跳变/POC 重置导致 HEVC 解码器报错）。 */
     volatile int sub_switch_req;
     volatile int sub_switch_done;
     volatile int sub_switch_ret;
     volatile int sub_switch_index;       /* 目标内嵌字幕流索引；-1 表示外挂或无字幕 */
     char sub_switch_path[512];           /* 外挂字幕本地/临时文件路径，空串表示无外挂 */
     char sub_switch_charenc[64];

     /* 热切换：Logo 原地切换请求（替换图片或显示/隐藏），仅重建视频滤镜图，不重启 RTSP 会话 */
     volatile int logo_switch_req;
     volatile int logo_switch_done;
     volatile int logo_switch_ret;
     char logo_switch_path[1024];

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





void add_input_streams( AVFormatContext *ic, int stream_index,int input_stream_index,bool hw,enum AVHWDeviceType type,AVBufferRef *hw_device_ctx,InputStream **input_streams);

int write_frame_to_audio_fifo(AVAudioFifo *fifo,
                                     uint8_t **new_data,
                                     int new_size);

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

int read_frame_from_audio_fifo(AVAudioFifo *fifo,
                                      AVCodecContext *occtx,
                                      AVFrame **frame,enum AVSampleFormat);
int hw_decoder_init(AVCodecContext *ctx, const enum AVHWDeviceType type,AVBufferRef **hw_device_ctx);

int hw_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *,OutputStream **),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams);

int simple_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams);

uint64_t simple_audio_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping, uint64_t s_pts,OutputStream **output_streams);

int simple_interleaved_write_frame_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int *stream_mapping,OutputStream **output_streams);

int complex_filter_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams,AVFilterGraph **filter_graph,AVFilterContext **mainsrc_ctx,AVFilterContext **logo_ctx,AVFilterContext **resultsink_ctx,FilterGraph *filter_graph_des );

int subtitle_logo_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *, OutputStream **),int *stream_mapping,AVFilterGraph **filter_graph,AVFilterContext **mainsrc_ctx,AVFilterContext **logo_ctx,AVFilterContext **resultsink_ctx,FilterGraph *filter_graph_des , OutputStream **);

int subtitle_logo_video_codec_func2(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *),int *stream_mapping,InputStream **input_streams,OutputStream **output_streams,AVFilterGraph **filter_graph,AVFilterContext **mainsrc_ctx,AVFilterContext **logo_ctx,AVFilterContext **resultsink_ctx,FilterGraph *filter_graph_des );

void *grow_array(void *array, int elem_size, int *size, int new_size);
int push_video_to_rtsp_subtitle_logo(const char *video_file_path, const int video_index, const int audio_index,const char *subtitle_file_path,AVFrame **logo_frame,const char *rtsp_push_path,bool if_hw,bool if_logo_fade,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames,TaskHandleProcessInfo *task_handle_process);

int handle_logo_fade(AVFrame *frame,uint64_t duration_frames,uint64_t interval_frames,uint64_t present_frames);

av_cold int init(AssContext *ass);
av_cold int init_subtitles( AssContext *ass );
int handle_subtitle(AVFrame *frame,AssContext *ass,AVRational time_base);

static int attachment_is_font(AVStream * st);
static void overlay_ass_image(AssContext *ass, AVFrame *picref,
                              const ASS_Image *image);

int audio_resample(AVFrame *frame, SwrContext **swr_ctx,const int in_sample_rate ,const enum AVSampleFormat in_sfmt,const uint64_t in_channel_layout,const int in_channels,const int in_nb_samples ,const int out_sample_rate ,const enum AVSampleFormat out_sfmt,const int64_t out_channel_layout);
int init_audio_filters(const char *filters_descr,AVFilterContext **buffersink_ctx, AVFilterContext **buffersrc_ctx ,AVFilterGraph **filter_graph_point,AVCodecContext *dec_ctx,AVRational time_base,AVCodecContext *enc_ctx);
int filter_audio_frame(AVFrame *frame,AVFilterContext *buffersink_ctx, AVFilterContext *buffersrc_ctx);


int subtitle_logo_native_video_codec_func(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *,OutputStream **),int *stream_mapping,AVFilterGraph **filter_graph,AVFilterContext **mainsrc_ctx,AVFilterContext **logo_ctx,AVFilterContext **resultsink_ctx,FilterGraph *filter_graph_des,OutputStream **output_streams );

/*
 * 只使用音频滤镜对不同音频格式进行转换,与不带only的音频滤镜不同的地方就是不预先根据frame_size的大小,对frame进行裁剪,而是通过buffersink设置frame_size自动处理。
 *
 */
uint64_t complex_filter_audio_codec_func_only(AVPacket *pkt,AVPacket *out_pkt,AVFrame *frame,AVCodecContext *dec_ctx,AVCodecContext **enc_ctx,AVFormatContext *fmt_ctx,AVFormatContext *ofmt_ctx,int out_stream_index,int (*handle_interleaved_write_frame)(AVPacket *,AVPacket *,AVFrame *,AVCodecContext *,AVCodecContext **,AVFormatContext *,AVFormatContext *,int *,OutputStream **),int *stream_mapping, uint64_t s_pts,OutputStream **output_streams,AVFilterContext **buffersink_ctx, AVFilterContext **buffersrc_ctx ,AVFilterGraph **filter_graph,char *afilter_desrc);

OutputStream *new_output_stream(AVFormatContext *oc,  int output_stream_index,bool hw,int codec_type,enum AVCodecID codec_id,OutputStream **output_streams );


#endif /*COMPLEX_FILTER_LAOFLCH_H*/
