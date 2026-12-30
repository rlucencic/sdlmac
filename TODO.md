# sdlmac to-do

## Roadmap (2026-12-30)

- [x] Add real SCSI disk emulation (for HD SC Setup and standard drivers). (Done 2026-12-30: full NCR 5380 PIO + Pseudo-DMA controller backed by `esp32emu/scsi` at SCSI ID 0 (`APPLE HD SC 40`) in `esp32mac/chips.c` behind `MAC_SCSI`; `SCSI 0` drive slot in `sdlmac`.)
- [x] Add serial over TCP. (Done 2026-12-30: Z8530 SCC TX/RX in `esp32mac/chips.c` wired to TCP `127.0.0.1:2330` for Modem and `127.0.0.1:2331` for Printer in `sdlmac`.)
- [x] Add LocalTalk networking. (Done 2026-12-30: Z8530 SCC Channel B SDLC/LLAP framing in `esp32mac/chips.c` bridged over UDP `127.0.0.1:2336` (`MAC_LT_PORT`/`MAC_LT_PEER`) in `sdlmac`.)
- [x] Add `.dc42` Disk Copy 4.2 floppy support. (Done 2026-12-30: Disk Copy 4.2 header parsing already in `esp32mac/sony.c`; added `.dc42` extension in `sdlmac`.)
- [x] Add `.woz` raw floppy support. (Done 2026-12-30: WOZ1/WOZ2 3.5" 400K/800K Macintosh GCR bitstream decoder in `esp32mac/sony.c` and `.woz` extension in `sdlmac`.)
