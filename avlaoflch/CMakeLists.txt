
set(FFMPEG_LIB_PREFIX /workspace/ffmpeg/lib)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libavcodec.so.59)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libavutil.so.57)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libavfilter.so.8)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libavfilter.a)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libswscale.so.6)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libavformat.so.59)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libswresample.so.4)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libx264.so.155)
list(APPEND FFMPEG_LIB ${FFMPEG_LIB_PREFIX}/libx265.so.179)

list(APPEND FFMPEG_LIB /lib/x86_64-linux-gnu/libass.so.9)
list(APPEND FFMPEG_LIB /lib/x86_64-linux-gnu/libm.so.6)

##list(APPEND FFMPEG_LIB_THREAD /lib/x86_64-linux-gnu/libpthread-2.31.so)

include_directories(/workspace/ffmpeg/ffmpeg_docker/FFmpeg)

# 共享实现：两条管线（CPU / CUDA）都从这里链接
add_library( avlaoflch SHARED
    complex_filter.c
    subtitle.c
    push_stream_thread.c
    push_stream_cuda_thread.c
    push_stream.c)
target_link_libraries(avlaoflch ${FFMPEG_LIB})

# 两个构建产物：仅入口不同，真正的管线都在 libavlaoflch 中
add_executable(PushStreamCudaThread push_stream_cuda_thread_m.c)
target_link_libraries(PushStreamCudaThread ${FFMPEG_LIB} ${FFMPEG_LIB_THREAD} avlaoflch)

add_executable(PushStreamThread push_stream_thread_m.c)
target_link_libraries(PushStreamThread ${FFMPEG_LIB} ${FFMPEG_LIB_THREAD} avlaoflch)

# 统一入口：默认 CPU 编解码，-c/--cuda 切换硬件加速
add_executable(PushStream push_stream_main.c)
target_link_libraries(PushStream ${FFMPEG_LIB} ${FFMPEG_LIB_THREAD} avlaoflch)

# REST 推流服务：Mongoose HTTP 接口，每个任务在独立线程中执行推流
# s3_fetch 负责把 s3:// 与 http(s) 资源下载到本地临时文件（字幕/Logo）
add_executable(PushStreamServer
    push_stream_server.c
    fingerprint.c
    s3_fetch.c
    third_party/mongoose/mongoose.c)
target_include_directories(PushStreamServer PRIVATE third_party/mongoose)
target_compile_features(PushStreamServer PRIVATE c_std_11)
target_link_libraries(PushStreamServer ${FFMPEG_LIB} ${FFMPEG_LIB_THREAD} avlaoflch pthread ssl crypto)

file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/fingerprint.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)

file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/complex_filter.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/push_stream_cuda_thread.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/push_stream_thread.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/subtitle.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/drawutils.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/version.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
