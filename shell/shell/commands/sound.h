#pragma once
#pragma GCC visibility push(hidden)
// `soundtest` (Faza II point 26): one second of a 440 Hz triangle wave
// through the audio subsystem - an 8 kHz mono 16-bit stream, so the
// mixer's resampling to the card's 48 kHz is exercised too. Prints the
// card, the stream's progress and the output peak.
void cmd_soundtest(void);
#pragma GCC visibility pop
