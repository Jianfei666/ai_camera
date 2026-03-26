#include <iostream>
#include <string>
#include <opencv2/opencv.hpp>
#include <unistd.h>
#include "SafeQueue.h"

extern "C" {
    #include <libavformat/avformat.h>
    #include <libavcodec/avcodec.h>
    #include <libavutil/avutil.h>
    #include <libavutil/time.h>
    #include <libavutil/opt.h>
    #include <libswscale/swscale.h>
    #include <libavutil/imgutils.h>
}

using namespace std;
using namespace cv;

SafeQueue<AVPacket*> packet_queue;

void network_push_thread(AVFormatContext* ofmt_ctx, AVRational enc_time_base, AVRational out_time_base, int out_stream_index){
    cout << "网络发送线程已启动，等待数据" << endl;

    long long start_time = av_gettime();

    while (true) {

        AVPacket* pkt = packet_queue.pop();

        // 控速发包（以编码后的包为准）
        int64_t pts_us = av_rescale_q(pkt->pts, enc_time_base, {1, AV_TIME_BASE});
        int64_t now_us = av_gettime() - start_time;

        if (pts_us >= now_us) {
            usleep(pts_us - now_us);
        }
        // 时间单位换算为RTSP单位
        pkt->pts = av_rescale_q(pkt->pts, enc_time_base, out_time_base);
        pkt->dts = av_rescale_q(pkt->dts, enc_time_base, out_time_base);
        pkt->duration = av_rescale_q(pkt->duration, enc_time_base, out_time_base);
        pkt->stream_index = out_stream_index;  // 流索引, 0 表示视频, 1 表示音频

        // 发给 ZLMediaKit
        av_interleaved_write_frame(ofmt_ctx, pkt);

        av_packet_free(&pkt);   // 释放 AVPacket
    }
    
}

int main() {

    const char* in_filename = "../都江堰.mp4";
    const char* out_url = "rtsp://127.0.0.1:554/live/ai_camera";

    AVFormatContext* ifmt_ctx = nullptr;

    avformat_open_input(&ifmt_ctx, in_filename, nullptr,nullptr);

    avformat_find_stream_info(ifmt_ctx,nullptr);

    int video_index_streams = 0;
    for (unsigned int i = 0; i < ifmt_ctx->nb_streams; i++) {
        if (ifmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            video_index_streams = i;
            break;
        }
    }

    AVStream* in_stream = ifmt_ctx->streams[video_index_streams];

    AVCodec* decoder = avcodec_find_decoder(in_stream->codecpar->codec_id);
    AVCodecContext* dec_ctx = avcodec_alloc_context3(decoder);

    avcodec_parameters_to_context(dec_ctx, in_stream->codecpar);
    avcodec_open2(dec_ctx, decoder, nullptr);

    AVFormatContext* ofmt_ctx = nullptr;
    avformat_alloc_output_context2(&ofmt_ctx, nullptr, "rtsp", out_url);

    // 解码器
    AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_H264);
    AVCodecContext* enc_ctx = avcodec_alloc_context3(encoder);

    enc_ctx->width = dec_ctx->width;
    enc_ctx->height = dec_ctx->height;
    enc_ctx->time_base = {1, 30};   // 时间刻度，一个刻度等于 1/30 秒
    enc_ctx->framerate = {30, 1};   // 规定真实的帧率 30帧/秒
    enc_ctx->pix_fmt = AV_PIX_FMT_YUV420P;  // 像素格式

    av_opt_set(enc_ctx->priv_data, "preset", "ultrafast", 0);   // 牺牲压缩率，加快速度编码
    av_opt_set(enc_ctx->priv_data, "tune", "zerolatency", 0);   // 零延迟，拿到一帧就吐这一帧，不缓存

    avcodec_open2(enc_ctx, encoder, nullptr);

    AVStream* out_stream = avformat_new_stream(ofmt_ctx, nullptr);
    avcodec_parameters_from_context(out_stream->codecpar,enc_ctx);  // 从编码器上下文复制参数到输出流，告诉ZLMediaKit，这个是H264
    out_stream->time_base = enc_ctx->time_base;

    // 连网线，开启tcp传输，写RTSP头
    AVDictionary* opt = nullptr;
    av_dict_set(&opt, "rtsp_transport", "tcp", 0);  // 开启tcp传输  键/值
    avio_open(&ofmt_ctx->pb, out_url, AVIO_FLAG_WRITE); // 打开输出文件
    avformat_write_header(ofmt_ctx, &opt);  // out_stream 的time_base被改成RTSP协议的时间刻度
    av_dict_free(&opt); // 释放字典

    // 初始化调色板 swscontext
    // YUV -> BGR 
    SwsContext* sws_yuv2bgr = sws_getContext(
        dec_ctx->width, dec_ctx->height, dec_ctx->pix_fmt,
        dec_ctx->width, dec_ctx->height,AV_PIX_FMT_BGR24,
        SWS_BILINEAR, nullptr, nullptr, nullptr
    );

    SwsContext* sws_bgr2yuv = sws_getContext(
        dec_ctx->width, dec_ctx->height, AV_PIX_FMT_BGR24,
        enc_ctx->width, enc_ctx->height, enc_ctx->pix_fmt,
        SWS_BILINEAR, nullptr, nullptr, nullptr
    );

    AVPacket* pkt_in = av_packet_alloc();
    AVPacket* pkt_out = av_packet_alloc();

    AVFrame* frame_yuv = av_frame_alloc();  // 解码出来的纯净YUV画面
    AVFrame* frame_bgr = av_frame_alloc();  // 准备交给OPENCV 的BGR画面
    AVFrame* frame_yuv_out = av_frame_alloc(); // 画完框，准备去编码的YUV画面

    // 给 frame_bgr 分配真实内存
    int bgr_size = av_image_get_buffer_size(AV_PIX_FMT_BGR24, dec_ctx->width, dec_ctx->height, 1);
    uint8_t* bgr_buffer = (uint8_t*) av_malloc(bgr_size);
    // 把内存填充到 frame_bgr，data指针指向buffer的正确位置
    av_image_fill_arrays(frame_bgr->data, frame_bgr->linesize, bgr_buffer, AV_PIX_FMT_BGR24, dec_ctx->width, dec_ctx->height, 1);

    // 给 frame_yuv_out 分配真实内存
    int yuv_size = av_image_get_buffer_size(enc_ctx->pix_fmt, enc_ctx->width, enc_ctx->height, 1);
    uint8_t* yuv_buffer = (uint8_t*) av_malloc(yuv_size);
    av_image_fill_arrays(frame_yuv_out->data, frame_yuv_out->linesize, yuv_buffer, enc_ctx->pix_fmt, enc_ctx->width, enc_ctx->height, 1);

    frame_yuv_out->width = enc_ctx->width;
    frame_yuv_out->height = enc_ctx->height;
    frame_yuv_out->format = enc_ctx->pix_fmt;

    cout << "生产车间已就绪！" << out_url << endl;

    std::thread push_thread(network_push_thread, ofmt_ctx, enc_ctx->time_base, out_stream->time_base, out_stream->index);
    push_thread.detach();

    int frame_count = 0;
    
    // 生产者循环：解码，画框，编码，放入传送带
    // 开始流水线
    while (true){

        if (av_read_frame(ifmt_ctx, pkt_in) < 0) {

            cout << "读取完毕" << endl;
            avio_seek(ifmt_ctx->pb, 0, SEEK_SET);   // 物理指针回到文件头
            avformat_seek_file(ifmt_ctx, -1, 0, 0, 0, 0);   // 逻辑指针回到文件头

            continue;
        }

        if (pkt_in->stream_index == video_index_streams) {
            // 送去解码
            if (avcodec_send_packet(dec_ctx, pkt_in) >= 0) {
                while (avcodec_receive_frame(dec_ctx, frame_yuv) >= 0) {
                    sws_scale(sws_yuv2bgr, frame_yuv->data, frame_yuv->linesize, 0, dec_ctx->height, frame_bgr->data, frame_bgr->linesize);
                    
                    Mat img(dec_ctx->height, dec_ctx->width, CV_8UC3, frame_bgr->data[0], frame_bgr->linesize[0]);
                    rectangle(img, Point(100,100), Point(400,300), Scalar(0,0,255), 4);
                    putText(img, "AI Tracking:"+to_string(frame_count), Point(100, 100), FONT_HERSHEY_SIMPLEX, 1.2, Scalar(255,0,0), 2);

                    if (frame_count % 10 < 5) {
                        circle(img, Point(50,50), 20, Scalar(0,0,255), -1); // 红灯
                    }

                    sws_scale(sws_bgr2yuv, frame_bgr->data, frame_bgr->linesize, 0, dec_ctx->height, frame_yuv_out->data, frame_yuv_out->linesize);

                    // 时间戳
                    frame_yuv_out->pts = frame_count;   // pts 表示在第几个刻度显示画面

                    if (avcodec_send_frame(enc_ctx, frame_yuv_out) >= 0) {
                        while(avcodec_receive_packet(enc_ctx, pkt_out) >=0) {

                            AVPacket* clone_pkt = av_packet_clone(pkt_out);
                            packet_queue.push(clone_pkt);
                            av_packet_unref(pkt_out);
                        }   
                    }
                    frame_count++;
                }
            }
        }
        av_packet_unref(pkt_in);    // 清理pkt的内存，避免内存泄露
        
    }
        
    av_write_trailer(ofmt_ctx);
    av_free(bgr_buffer);
    av_free(yuv_buffer);
    av_frame_free(&frame_bgr);
    av_frame_free(&frame_yuv);
    av_frame_free(&frame_yuv_out);
    sws_freeContext(sws_yuv2bgr);
    sws_freeContext(sws_bgr2yuv);
    av_packet_free(&pkt_in);
    av_packet_free(&pkt_out);
    avcodec_free_context(&dec_ctx);
    avcodec_free_context(&enc_ctx);
    avformat_close_input(&ifmt_ctx);
    avio_close(ofmt_ctx->pb);
    avformat_free_context(ofmt_ctx);

    cout << "流水线结束" << endl;    

    return 0;
}
