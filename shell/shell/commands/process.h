#pragma once

#pragma GCC visibility push(hidden)

void cmd_tasks(void);
void cmd_procs(void);
void cmd_ps(void);
void cmd_objs(void);
void cmd_chan(void);
void cmd_send(void);
void cmd_install(void);
void cmd_spawn(void);
void cmd_installm(void);
void cmd_spawnm(void);
void cmd_users(void);
void cmd_ustacktest(const char* mode);
void cmd_fputest(const char* mode);
void cmd_rngtest(void);
void cmd_cryptotest(void);
void cmd_tlstest(const char* args);
void cmd_nettest(const char* args);
void cmd_gfxtest_ring3(void);
void cmd_apptest(void);
void cmd_browsertest(const char* args);
void cmd_wptest(const char* mode);

#pragma GCC visibility pop
