
# 系统没装 libass-dev / libssl-dev（无 /usr/include/ass 与 libssl.so 链接名），
# 这里在构建目录里现造两层“开发文件”，保证纯 cmake 构建可复现，不污染源码树。
# 1) <ass/ass.h>：libass 源码树里的头文件按 ass/ 层级暴露
set(LIBASS_SRC /workspace/ffmpeg/libass)
if(EXISTS ${LIBASS_SRC}/libass/ass.h)
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/shim/include)
    if(NOT EXISTS ${CMAKE_BINARY_DIR}/shim/include/ass)
        file(CREATE_LINK ${LIBASS_SRC}/libass ${CMAKE_BINARY_DIR}/shim/include/ass SYMBOLIC)
    endif()
    include_directories(${CMAKE_BINARY_DIR}/shim/include)
endif()

# 2) -lssl / -lcrypto：把运行库 .so.3 以标准链接名软链到构建目录
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/shim/lib)
foreach(lib ssl crypto)
    if(EXISTS /usr/lib/x86_64-linux-gnu/lib${lib}.so.3 AND NOT EXISTS ${CMAKE_BINARY_DIR}/shim/lib/lib${lib}.so)
        file(CREATE_LINK /usr/lib/x86_64-linux-gnu/lib${lib}.so.3 ${CMAKE_BINARY_DIR}/shim/lib/lib${lib}.so SYMBOLIC)
    endif()
endforeach()
link_directories(${CMAKE_BINARY_DIR}/shim/lib)

# 3) openssl 头文件：系统没装 libssl-dev，用 Node 自带的 openssl 头（历史上一直这么编）
if(EXISTS /usr/include/node/openssl/err.h)
    include_directories(/usr/include/node)
elseif(EXISTS /workspace/nodejs/node-v22.14.0-linux-x64/include/node/openssl/err.h)
    include_directories(/workspace/nodejs/node-v22.14.0-linux-x64/include/node)
endif()

# libavcodec 依赖的 vpx / fdk-aac 等没有开发链接名，链接期允许共享库保留未定义符号
# （与历史构建一致：运行期由镜像内的依赖库解析）
if(UNIX AND NOT APPLE)
    add_link_options(-Wl,--allow-shlib-undefined)
endif()

# GCC 14 把 return-mismatch / implicit-function-declaration 等默认当错误，
# 这个老代码库不做整改，只降级为警告。
if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 14)
    add_compile_options(
        -Wno-error=incompatible-pointer-types
        -Wno-error=return-type
        -Wno-error=return-mismatch
        -Wno-error=int-conversion
        -Wno-error=implicit-function-declaration)
endif()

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
    hot_switch.c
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
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/hot_switch.h DESTINATION ${CMAKE_BINARY_DIR}/avlaoflch)
