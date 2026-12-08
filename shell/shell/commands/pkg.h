#pragma once
#pragma GCC visibility push(hidden)
// `mpkg list | available | install <name|path.mapp> | remove <name> |
// update` (Faza II point 29) - the package manager's command line, over
// kernel/pkg/pkg.h.
void cmd_mpkg(const char* line);
#pragma GCC visibility pop
