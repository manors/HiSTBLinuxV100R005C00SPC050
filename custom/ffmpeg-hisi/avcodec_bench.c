#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int bench(const char *file, const char *codec_name) {
    AVFormatContext *fmt = NULL;
    AVCodec *codec = avcodec_find_decoder_by_name(codec_name);
    AVCodecContext *ctx;
    AVPacket pkt;
    AVFrame *frm = av_frame_alloc();
    int vidx = -1, frames = 0;
    double t0, t1;

    if (!codec) { fprintf(stderr, "No codec %s\n", codec_name); return 1; }
    if (avformat_open_input(&fmt, file, NULL, NULL) < 0) return 1;
    avformat_find_stream_info(fmt, NULL);
    for (unsigned i = 0; i < fmt->nb_streams; i++)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vidx = i; break; }
    ctx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(ctx, fmt->streams[vidx]->codecpar);
    if (avcodec_open2(ctx, codec, NULL) < 0) { fprintf(stderr, "open2 fail\n"); return 1; }

    t0 = now_sec();
    while (av_read_frame(fmt, &pkt) >= 0) {
        if (pkt.stream_index == vidx) {
            avcodec_send_packet(ctx, &pkt);
            while (avcodec_receive_frame(ctx, frm) == 0) frames++;
        }
        av_packet_unref(&pkt);
    }
    avcodec_send_packet(ctx, NULL);
    while (avcodec_receive_frame(ctx, frm) == 0) frames++;
    t1 = now_sec();

    printf("%-10s: %d frames (%dx%d fmt=%d) in %.3f s -> %.1f fps\n",
           codec_name, frames, frm->width, frm->height, frm->format,
           t1 - t0, frames / (t1 - t0));

    av_frame_free(&frm);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return 0;
}

int main(int argc, char **argv) {
    const char *f = argc > 1 ? argv[1] : "/tmp/test_1080p.h264";
    bench(f, "h264_hisi");
    bench(f, "h264");
    return 0;
}
