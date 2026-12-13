#pragma once

#pragma GCC visibility push(hidden)

void cmd_acpi(void);
void cmd_smp(void);
void cmd_idletest(void);
void cmd_clipboard(void);
void cmd_launch(const char* arg);
void cmd_rngdump(const char* arg);

#pragma GCC visibility pop
