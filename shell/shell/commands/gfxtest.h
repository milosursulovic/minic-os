#pragma once

#pragma GCC visibility push(hidden)

// gfxtest [ring3]: the shared graphics libraries checked in the kernel, or
// in a ring3 program (same check, same inputs, same output).
void cmd_gfxtest(const char* args);

#pragma GCC visibility pop
