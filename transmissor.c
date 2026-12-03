#include <gst/gst.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_IP "127.0.0.1"
#define DEFAULT_PORTA 5000
#define DEFAULT_LARGURA 640
#define DEFAULT_ALTURA 480
#define DEFAULT_FPS 30
#define ARQUIVO_SAIDA "video_transmissor.mp4"

static volatile sig_atomic_t g_encerrar = 0;

static void tratar_sinal(int sig)
{
    (void)sig;
    g_encerrar = 1;
}

static gboolean parse_resolucao(const char *str, int *largura, int *altura)
{
    int w = 0, h = 0;
    if (sscanf(str, "%dx%d", &w, &h) != 2 && sscanf(str, "%dX%d", &w, &h) != 2)
    {
        return FALSE;
    }
    if (w < 64 || h < 64 || w > 3840 || h > 2160)
    {
        return FALSE;
    }
    // H.264 (I420) exige dimensoes pares
    *largura = (w / 2) * 2;
    *altura = (h / 2) * 2;
    return TRUE;
}

static guint calcular_bitrate_kbps(int largura, int altura, int fps)
{
    double pixels_por_seg = (double)largura * (double)altura * (double)fps;
    guint bitrate = (guint)(pixels_por_seg * 0.00012);
    if (bitrate < 300) bitrate = 300;
    if (bitrate > 8000) bitrate = 8000;
    return bitrate;
}

static int executar_transmissor(const char *ip, int porta, int largura, int altura, int fps)
{
    GstElement *pipeline = NULL;
    GstElement *source = NULL;
    GstElement *capsfilter = NULL;
    GstElement *videoconvert = NULL;
    GstElement *encoder = NULL;
    GstElement *tee = NULL;

    // Ramo 1: gravacao local em arquivo MP4
    GstElement *queue_arquivo = NULL;
    GstElement *parse_arquivo = NULL;
    GstElement *muxer = NULL;
    GstElement *file_sink = NULL;

    // Ramo 2: transmissao simultanea via RTP/UDP
    GstElement *queue_rede = NULL;
    GstElement *parse_rede = NULL;
    GstElement *payloader = NULL;
    GstElement *udp_sink = NULL;

    GstPad *tee_arquivo_pad = NULL;
    GstPad *queue_arquivo_pad = NULL;
    GstPad *tee_rede_pad = NULL;
    GstPad *queue_rede_pad = NULL;

    GstCaps *video_caps = NULL;
    GstBus *bus = NULL;
    GstStateChangeReturn ret;

    guint bitrate = calcular_bitrate_kbps(largura, altura, fps);

    pipeline = gst_pipeline_new("pipeline-transmissor-video");
    source = gst_element_factory_make("videotestsrc", "fonte_video");
    capsfilter = gst_element_factory_make("capsfilter", "filtro_qualidade");
    videoconvert = gst_element_factory_make("videoconvert", "conversor_video");
    encoder = gst_element_factory_make("x264enc", "codificador_h264");
    tee = gst_element_factory_make("tee", "divisor_fluxo");

    queue_arquivo = gst_element_factory_make("queue", "fila_arquivo");
    parse_arquivo = gst_element_factory_make("h264parse", "parser_arquivo");
    muxer = gst_element_factory_make("mp4mux", "muxer_mp4");
    file_sink = gst_element_factory_make("filesink", "saida_arquivo");

    queue_rede = gst_element_factory_make("queue", "fila_rede");
    parse_rede = gst_element_factory_make("h264parse", "parser_rede");
    payloader = gst_element_factory_make("rtph264pay", "empacotador_rtp");
    udp_sink = gst_element_factory_make("udpsink", "saida_udp");

    if (!pipeline || !source || !capsfilter || !videoconvert || !encoder || !tee ||
        !queue_arquivo || !parse_arquivo || !muxer || !file_sink ||
        !queue_rede || !parse_rede || !payloader || !udp_sink)
    {
        g_printerr("Erro ao criar elementos GStreamer do transmissor.\n");
        if (pipeline) gst_object_unref(pipeline);
        return -1;
    }

    // Fonte unica em tempo real
    g_object_set(source, "is-live", TRUE, NULL);
    gst_util_set_object_arg(G_OBJECT(source), "pattern", "ball");

    // Dois parametros de qualidade: Resolucao e FPS
    gchar *caps_str = g_strdup_printf(
        "video/x-raw, format=I420, width=%d, height=%d, framerate=%d/1",
        largura, altura, fps
    );
    video_caps = gst_caps_from_string(caps_str);
    g_object_set(capsfilter, "caps", video_caps, NULL);
    gst_caps_unref(video_caps);
    g_free(caps_str);

    // Codificador H.264 de baixa latencia com keyframe a cada 1 segundo
    gst_util_set_object_arg(G_OBJECT(encoder), "tune", "zerolatency");
    gst_util_set_object_arg(G_OBJECT(encoder), "speed-preset", "ultrafast");
    g_object_set(encoder,
                 "bitrate", bitrate,
                 "key-int-max", (guint)fps,
                 NULL);

    g_object_set(file_sink, "location", ARQUIVO_SAIDA, NULL);

    g_object_set(parse_rede, "config-interval", -1, NULL);
    g_object_set(payloader, "pt", (guint)96, "config-interval", -1, NULL);
    g_object_set(udp_sink,
                 "host", ip,
                 "port", porta,
                 "sync", FALSE,
                 NULL);

    gst_bin_add_many(GST_BIN(pipeline),
                     source, capsfilter, videoconvert, encoder, tee,
                     queue_arquivo, parse_arquivo, muxer, file_sink,
                     queue_rede, parse_rede, payloader, udp_sink,
                     NULL);

    if (!gst_element_link_many(source, capsfilter, videoconvert, encoder, tee, NULL) ||
        !gst_element_link_many(queue_arquivo, parse_arquivo, muxer, file_sink, NULL) ||
        !gst_element_link_many(queue_rede, parse_rede, payloader, udp_sink, NULL))
    {
        g_printerr("Erro ao conectar elementos da pipeline do transmissor.\n");
        gst_object_unref(pipeline);
        return -1;
    }

    // Requisicao manual dos request pads do tee para os dois ramos
    tee_arquivo_pad = gst_element_request_pad_simple(tee, "src_%u");
    queue_arquivo_pad = gst_element_get_static_pad(queue_arquivo, "sink");
    tee_rede_pad = gst_element_request_pad_simple(tee, "src_%u");
    queue_rede_pad = gst_element_get_static_pad(queue_rede, "sink");

    if (!tee_arquivo_pad || !queue_arquivo_pad || !tee_rede_pad || !queue_rede_pad ||
        gst_pad_link(tee_arquivo_pad, queue_arquivo_pad) != GST_PAD_LINK_OK ||
        gst_pad_link(tee_rede_pad, queue_rede_pad) != GST_PAD_LINK_OK)
    {
        g_printerr("Erro ao conectar pads do tee.\n");
        if (queue_arquivo_pad) gst_object_unref(queue_arquivo_pad);
        if (queue_rede_pad) gst_object_unref(queue_rede_pad);
        if (tee_arquivo_pad)
        {
            gst_element_release_request_pad(tee, tee_arquivo_pad);
            gst_object_unref(tee_arquivo_pad);
        }
        if (tee_rede_pad)
        {
            gst_element_release_request_pad(tee, tee_rede_pad);
            gst_object_unref(tee_rede_pad);
        }
        gst_object_unref(pipeline);
        return -1;
    }

    gst_object_unref(queue_arquivo_pad);
    gst_object_unref(queue_rede_pad);

    g_encerrar = 0;
    signal(SIGINT, tratar_sinal);
    signal(SIGTERM, tratar_sinal);

    printf("\nTransmitindo para %s:%d (%dx%d @ %d fps)\n", ip, porta, largura, altura, fps);
    printf("Gravando em: %s\n", ARQUIVO_SAIDA);
    printf("Pressione Ctrl+C para encerrar.\n");
    fflush(stdout);

    ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr("Erro ao iniciar pipeline do transmissor.\n");
        gst_element_release_request_pad(tee, tee_arquivo_pad);
        gst_object_unref(tee_arquivo_pad);
        gst_element_release_request_pad(tee, tee_rede_pad);
        gst_object_unref(tee_rede_pad);
        gst_object_unref(pipeline);
        return -1;
    }

    bus = gst_element_get_bus(pipeline);
    gboolean executando = TRUE;
    gboolean eos_enviado = FALSE;
    gint64 inicio_eos_us = 0;

    while (executando)
    {
        if (g_encerrar && !eos_enviado)
        {
            printf("\nEncerrando transmissor (EOS)...\n");
            fflush(stdout);
            gst_element_send_event(pipeline, gst_event_new_eos());
            eos_enviado = TRUE;
            inicio_eos_us = g_get_monotonic_time();
        }

        GstMessage *msg = gst_bus_timed_pop_filtered(
            bus,
            250 * GST_MSECOND,
            GST_MESSAGE_ERROR | GST_MESSAGE_EOS
        );

        if (msg != NULL)
        {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR)
            {
                GError *err = NULL;
                gchar *debug_info = NULL;
                gst_message_parse_error(msg, &err, &debug_info);
                g_printerr("\nErro (%s): %s\n", GST_OBJECT_NAME(msg->src), err->message);
                g_clear_error(&err);
                g_free(debug_info);
                executando = FALSE;
            }
            else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
            {
                executando = FALSE;
            }
            gst_message_unref(msg);
        }
        else if (!eos_enviado)
        {
            gint64 pos = 0;
            if (gst_element_query_position(pipeline, GST_FORMAT_TIME, &pos))
            {
                gint64 segs = pos / GST_SECOND;
                printf("\rTempo: %02ld:%02ld", (long)(segs / 60), (long)(segs % 60));
                fflush(stdout);
            }
        }
        else if (g_get_monotonic_time() - inicio_eos_us > 5 * G_USEC_PER_SEC)
        {
            g_printerr("Timeout aguardando EOS.\n");
            executando = FALSE;
        }
    }

    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);

    gst_element_release_request_pad(tee, tee_arquivo_pad);
    gst_object_unref(tee_arquivo_pad);
    gst_element_release_request_pad(tee, tee_rede_pad);
    gst_object_unref(tee_rede_pad);

    gst_object_unref(pipeline);

    FILE *f = fopen(ARQUIVO_SAIDA, "rb");
    if (f)
    {
        fseek(f, 0, SEEK_END);
        long tamanho = ftell(f);
        fclose(f);
        printf("Arquivo %s salvo (%.1f KB).\n", ARQUIVO_SAIDA, (double)tamanho / 1024.0);
    }

    return 0;
}

int main(int argc, char *argv[])
{
    char ip[64] = DEFAULT_IP;
    int porta = DEFAULT_PORTA;
    int largura = DEFAULT_LARGURA;
    int altura = DEFAULT_ALTURA;
    int fps = DEFAULT_FPS;
    char buffer[128];

    gst_init(&argc, &argv);

    printf("Transmissor de Video\n");

    printf("IP de destino [%s]: ", DEFAULT_IP);
    fflush(stdout);
    if (fgets(buffer, sizeof(buffer), stdin) && buffer[0] != '\n')
    {
        buffer[strcspn(buffer, "\r\n")] = '\0';
        if (strlen(buffer) > 0)
        {
            strncpy(ip, buffer, sizeof(ip) - 1);
            ip[sizeof(ip) - 1] = '\0';
        }
    }

    printf("Porta UDP [%d]: ", DEFAULT_PORTA);
    fflush(stdout);
    if (fgets(buffer, sizeof(buffer), stdin) && buffer[0] != '\n')
    {
        int p = atoi(buffer);
        if (p >= 1 && p <= 65535)
            porta = p;
        else
            printf("Porta invalida, usando %d.\n", DEFAULT_PORTA);
    }

    printf("Resolucao (ex: 320x240, 640x480, 1280x720) [%dx%d]: ", DEFAULT_LARGURA, DEFAULT_ALTURA);
    fflush(stdout);
    if (fgets(buffer, sizeof(buffer), stdin) && buffer[0] != '\n')
    {
        buffer[strcspn(buffer, "\r\n")] = '\0';
        if (!parse_resolucao(buffer, &largura, &altura))
        {
            printf("Resolucao invalida, usando %dx%d.\n", DEFAULT_LARGURA, DEFAULT_ALTURA);
        }
    }

    printf("Taxa de quadros - FPS (1 a 120) [%d]: ", DEFAULT_FPS);
    fflush(stdout);
    if (fgets(buffer, sizeof(buffer), stdin) && buffer[0] != '\n')
    {
        int f = atoi(buffer);
        if (f >= 1 && f <= 120)
            fps = f;
        else
            printf("FPS invalido, usando %d.\n", DEFAULT_FPS);
    }

    return executar_transmissor(ip, porta, largura, altura, fps);
}
