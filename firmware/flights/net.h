// Wi-Fi for the board: it fetches flights itself and serves its settings page.
// Board only: the emulator build does not include this.
#pragma once

void netBegin();

// Call from loop(). Runs the settings page and passes each display line from the latest
// poll to handle, in the same format as the serial lines.
void netLoop(void (*handle)(char *line));
