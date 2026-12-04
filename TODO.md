# esp32emu roadmap

Proposed work in priority order. See [Using it](README.md#using-it) and the [web API](README.md#web-api) for the current project.

1. **Keep internal DMA RAM from running dry during web transfers.** The SD
   soak (CLAUDE.md, "SD under memory pressure") took it to 12 bytes on the
   MaTouch and 28 on the Tab5 while uploads ran; the guest's disk load
   alone left 8 KB and ~40 KB. Find what takes it (heap tracing by caps
   during an upload: WiFi's dynamic RX buffers, lwIP, the hosted SDIO
   driver), then cap it so a margin (16 KB?) stays, and measure the
   upload speed it costs with `tools/sd_soak.py`.

2. **Add a shared runtime build matrix.** Document a reproducible job that
   checks out sibling projects at explicit revisions, builds both board targets
   with representative machine configs and runs the ROM-free host tests. Start
   with the shared presenter checks and one machine build per target.
