// Entry point: runs the flights sketch on the esp-synth emulated board.
// Same flags as synth_emu (esp-synth/emulator/PROTOCOL.md), without audio.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include "emu_hw.h"

#include "../firmware/flights/flights.ino"

int main(int argc, char **argv) {
  emu::Config cfg;
  std::string script, frame;
  long durationMs = -1;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--frame-fd")) cfg.frameFd = atoi(argv[i + 1]);
    else if (!strcmp(argv[i], "--hw-fd")) cfg.hwFd = atoi(argv[i + 1]);
    else if (!strcmp(argv[i], "--script")) script = argv[i + 1];
    else if (!strcmp(argv[i], "--duration")) durationMs = atol(argv[i + 1]);
    else if (!strcmp(argv[i], "--frame")) frame = argv[i + 1];
    else { fprintf(stderr, "flights_emu: unknown argument %s\n", argv[i]); return 2; }
  }

  if (script.empty()) {
    cfg.mode = emu::Mode::Realtime;
    emu::init(cfg);
    emu::startRealtimeThreads();
    setup();
    for (;;) loop();
  }

  cfg.mode = emu::Mode::Virtual;
  emu::init(cfg);
  if (durationMs < 0 || !emu::loadScript(script)) {
    fprintf(stderr, "flights_emu: bad --script or --duration\n");
    return 2;
  }
  setup();
  while (emu::nowUs() < (uint64_t)durationMs * 1000) loop();
  fflush(stdout);
  return frame.empty() || emu::writePbm(frame) ? 0 : 1;
}
