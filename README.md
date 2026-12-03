# Transmissor e Receptor de Vídeo (GStreamer)

## Compilação

```bash
gcc transmissor.c -o transmissor $(pkg-config --cflags --libs gstreamer-1.0)
gcc receptor.c -o receptor $(pkg-config --cflags --libs gstreamer-1.0)
```

## Execução

Abra dois terminais na pasta `Prova`.

**Terminal 1 — Receptor:**

```bash
./receptor
```

**Terminal 2 — Transmissor:**

```bash
./transmissor
```

Informe os parâmetros solicitados no terminal (ou pressione Enter para usar os valores padrão).

## Encerrar execução

Pressione `Ctrl+C` no terminal do transmissor para encerrar com segurança (EOS). Os vídeos
serão salvos em `video_transmissor.mp4` e `video_receptor.mp4`.
