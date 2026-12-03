#include <gst/gst.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_PORTA 5000
#define LATENCIA_JITTER_MS 100
#define TIMEOUT_RECEPCAO_NS (5ULL * GST_SECOND)
#define ARQUIVO_SAIDA "video_receptor.mp4"

static volatile sig_atomic_t g_encerrar = 0;

static void tratar_sinal(int sig)
{
    (void)sig;
    g_encerrar = 1;
}

typedef struct
{
    GMutex mutex;
    gboolean recebendo;
    gdouble fps_medio;
    guint medicoes;
} ReceptorStats;

// Callback acionado periodicamente pelo fpsdisplaysink com a taxa de quadros
static void on_fps_measurements(GstElement *fpssink, gdouble fps, gdouble droprate,
                                gdouble avgfps, gpointer user_data)
{
    (void)droprate;
    ReceptorStats *stats = (ReceptorStats *)user_data;
    guint renderizados = 0;
    guint descartados = 0;

    g_object_get(fpssink,
                 "frames-rendered", &renderizados,
                 "frames-dropped", &descartados,
                 NULL);

    g_mutex_lock(&stats->mutex);
    stats->recebendo = TRUE;
    stats->fps_medio = avgfps;
    stats->medicoes++;
    g_mutex_unlock(&stats->mutex);

    printf("\rFPS: %5.2f | Medio: %5.2f | Quadros: %u | Perdidos: %u   ",
           fps, avgfps, renderizados, descartados);
    fflush(stdout);
}

static int executar_receptor(int porta)
{
    GstElement *pipeline = NULL;
    GstElement *src = NULL;
    GstElement *jitterbuffer = NULL;
    GstElement *depayloader = NULL;
    GstElement *parser_entrada = NULL;
    GstElement *tee = NULL;

    // Ramo 1: gravacao do fluxo recebido em arquivo MP4
    GstElement *queue_arquivo = NULL;
    GstElement *parse_arquivo = NULL;
    GstElement *muxer = NULL;
    GstElement *file_sink = NULL;

    // Ramo 2: decodificacao, reproducao e medicao de FPS
    GstElement *queue_video = NULL;
    GstElement *decoder = NULL;
    GstElement *videoconvert = NULL;
    GstElement *video_sink = NULL;
    GstElement *fps_sink = NULL;

    GstPad *tee_arquivo_pad = NULL;
    GstPad *queue_arquivo_pad = NULL;
    GstPad *tee_video_pad = NULL;
    GstPad *queue_video_pad = NULL;

    GstCaps *rtp_caps = NULL;
    GstBus *bus = NULL;
    GstStateChangeReturn ret;

    ReceptorStats stats;
    memset(&stats, 0, sizeof(ReceptorStats));
    g_mutex_init(&stats.mutex);

    pipeline = gst_pipeline_new("pipeline-receptor-video");
    src = gst_element_factory_make("udpsrc", "fonte_udp");
    jitterbuffer = gst_element_factory_make("rtpjitterbuffer", "buffer_jitter");
    depayloader = gst_element_factory_make("rtph264depay", "desempacotador_rtp");
    parser_entrada = gst_element_factory_make("h264parse", "parser_entrada");
    tee = gst_element_factory_make("tee", "divisor_fluxo");

    queue_arquivo = gst_element_factory_make("queue", "fila_arquivo");
    parse_arquivo = gst_element_factory_make("h264parse", "parser_arquivo");
    muxer = gst_element_factory_make("mp4mux", "muxer_mp4");
    file_sink = gst_element_factory_make("filesink", "saida_arquivo");

    queue_video = gst_element_factory_make("queue", "fila_video");
    decoder = gst_element_factory_make("avdec_h264", "decodificador_h264");
    videoconvert = gst_element_factory_make("videoconvert", "conversor_video");
    video_sink = gst_element_factory_make("autovideosink", "reprodutor_video");
    fps_sink = gst_element_factory_make("fpsdisplaysink", "medidor_fps");

    if (!pipeline || !src || !jitterbuffer || !depayloader || !parser_entrada || !tee ||
        !queue_arquivo || !parse_arquivo || !muxer || !file_sink ||
        !queue_video || !decoder || !videoconvert || !video_sink || !fps_sink)
    {
        g_printerr("Erro ao criar elementos GStreamer do receptor.\n");
        if (video_sink)
            gst_object_unref(video_sink);
        if (pipeline)
            gst_object_unref(pipeline);
        g_mutex_clear(&stats.mutex);
        return -1;
    }

    // Configuracao de recepcao RTP H.264 local
    rtp_caps = gst_caps_from_string(
        "application/x-rtp, media=(string)video, clock-rate=(int)90000, "
        "encoding-name=(string)H264, payload=(int)96");
    g_object_set(src,
                 "address", "0.0.0.0",
                 "port", porta,
                 "caps", rtp_caps,
                 "timeout", (guint64)TIMEOUT_RECEPCAO_NS,
                 NULL);
    gst_caps_unref(rtp_caps);

    g_object_set(jitterbuffer, "latency", (guint)LATENCIA_JITTER_MS, NULL);
    g_object_set(file_sink, "location", ARQUIVO_SAIDA, NULL);

    // Configuracao do fpsdisplaysink para exibicao e medicao de FPS
    g_object_set(fps_sink,
                 "video-sink", video_sink,
                 "text-overlay", TRUE,
                 "signal-fps-measurements", TRUE,
                 "fps-update-interval", 500,
                 "sync", TRUE,
                 NULL);

    g_signal_connect(fps_sink, "fps-measurements", G_CALLBACK(on_fps_measurements), &stats);

    gst_bin_add_many(GST_BIN(pipeline),
                     src, jitterbuffer, depayloader, parser_entrada, tee,
                     queue_arquivo, parse_arquivo, muxer, file_sink,
                     queue_video, decoder, videoconvert, fps_sink,
                     NULL);

    if (!gst_element_link_many(src, jitterbuffer, depayloader, parser_entrada, tee, NULL) ||
        !gst_element_link_many(queue_arquivo, parse_arquivo, muxer, file_sink, NULL) ||
        !gst_element_link_many(queue_video, decoder, videoconvert, fps_sink, NULL))
    {
        g_printerr("Erro ao conectar elementos da pipeline do receptor.\n");
        gst_object_unref(pipeline);
        g_mutex_clear(&stats.mutex);
        return -1;
    }

    // Requisicao manual dos request pads do tee
    tee_arquivo_pad = gst_element_request_pad_simple(tee, "src_%u");
    queue_arquivo_pad = gst_element_get_static_pad(queue_arquivo, "sink");
    tee_video_pad = gst_element_request_pad_simple(tee, "src_%u");
    queue_video_pad = gst_element_get_static_pad(queue_video, "sink");

    if (!tee_arquivo_pad || !queue_arquivo_pad || !tee_video_pad || !queue_video_pad ||
        gst_pad_link(tee_arquivo_pad, queue_arquivo_pad) != GST_PAD_LINK_OK ||
        gst_pad_link(tee_video_pad, queue_video_pad) != GST_PAD_LINK_OK)
    {
        g_printerr("Erro ao conectar pads do tee no receptor.\n");
        if (queue_arquivo_pad)
            gst_object_unref(queue_arquivo_pad);
        if (queue_video_pad)
            gst_object_unref(queue_video_pad);
        if (tee_arquivo_pad)
        {
            gst_element_release_request_pad(tee, tee_arquivo_pad);
            gst_object_unref(tee_arquivo_pad);
        }
        if (tee_video_pad)
        {
            gst_element_release_request_pad(tee, tee_video_pad);
            gst_object_unref(tee_video_pad);
        }
        gst_object_unref(pipeline);
        g_mutex_clear(&stats.mutex);
        return -1;
    }

    gst_object_unref(queue_arquivo_pad);
    gst_object_unref(queue_video_pad);

    g_encerrar = 0;
    signal(SIGINT, tratar_sinal);
    signal(SIGTERM, tratar_sinal);

    printf("\nAguardando video na porta %d (gravando em %s)\n", porta, ARQUIVO_SAIDA);
    printf("Pressione Ctrl+C para encerrar.\n");
    fflush(stdout);

    // Inicio da execucao da pipeline
    ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr("Erro ao iniciar pipeline do receptor.\n");
        gst_element_release_request_pad(tee, tee_arquivo_pad);
        gst_object_unref(tee_arquivo_pad);
        gst_element_release_request_pad(tee, tee_video_pad);
        gst_object_unref(tee_video_pad);
        gst_object_unref(pipeline);
        g_mutex_clear(&stats.mutex);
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
            printf("\nEncerrando receptor (EOS)...\n");
            fflush(stdout);
            gst_element_send_event(pipeline, gst_event_new_eos());
            eos_enviado = TRUE;
            inicio_eos_us = g_get_monotonic_time();
        }

        GstMessage *msg = gst_bus_timed_pop_filtered(
            bus,
            250 * GST_MSECOND,
            GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_ELEMENT);

        if (msg != NULL)
        {
            switch (GST_MESSAGE_TYPE(msg))
            {
            case GST_MESSAGE_ERROR:
            {
                GError *err = NULL;
                gchar *debug_info = NULL;
                gst_message_parse_error(msg, &err, &debug_info);
                if (err && strstr(err->message, "Output window was closed") != NULL)
                {
                    printf("\nJanela de video fechada.\n");
                }
                else
                {
                    g_printerr("\nErro (%s): %s\n",
                               GST_OBJECT_NAME(msg->src), err ? err->message : "desconhecido");
                }
                g_clear_error(&err);
                g_free(debug_info);
                executando = FALSE;
                break;
            }
            case GST_MESSAGE_EOS:
            {
                executando = FALSE;
                break;
            }
            case GST_MESSAGE_ELEMENT:
            {
                const GstStructure *s = gst_message_get_structure(msg);
                if (s && gst_structure_has_name(s, "GstUDPSrcTimeout"))
                {
                    g_mutex_lock(&stats.mutex);
                    gboolean estava_recebendo = stats.recebendo;
                    g_mutex_unlock(&stats.mutex);

                    if (estava_recebendo && !eos_enviado)
                    {
                        printf("\nTransmissao encerrada (timeout UDP). Finalizando arquivo (EOS)...\n");
                        fflush(stdout);
                        gst_element_send_event(pipeline, gst_event_new_eos());
                        eos_enviado = TRUE;
                        inicio_eos_us = g_get_monotonic_time();
                    }
                }
                break;
            }
            default:
                break;
            }
            gst_message_unref(msg);
        }
        else if (eos_enviado && (g_get_monotonic_time() - inicio_eos_us > 5 * G_USEC_PER_SEC))
        {
            g_printerr("Timeout aguardando EOS.\n");
            executando = FALSE;
        }
    }

    guint total_renderizados = 0;
    guint total_descartados = 0;
    g_object_get(fps_sink,
                 "frames-rendered", &total_renderizados,
                 "frames-dropped", &total_descartados,
                 NULL);

    g_mutex_lock(&stats.mutex);
    gdouble media_final = stats.fps_medio;
    guint total_medicoes = stats.medicoes;
    g_mutex_unlock(&stats.mutex);

    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);

    gst_element_release_request_pad(tee, tee_arquivo_pad);
    gst_object_unref(tee_arquivo_pad);
    gst_element_release_request_pad(tee, tee_video_pad);
    gst_object_unref(tee_video_pad);

    gst_object_unref(pipeline);
    g_mutex_clear(&stats.mutex);

    if (total_medicoes > 0)
    {
        printf("Resumo: %u quadros, %u perdidos, FPS medio %.2f.\n",
               total_renderizados, total_descartados, media_final);
    }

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
    int porta = DEFAULT_PORTA;
    char buffer[128];

    gst_init(&argc, &argv);

    printf("Receptor de Video\n");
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

    return executar_receptor(porta);
}
