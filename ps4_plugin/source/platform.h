#pragma once
#include <stddef.h>

// 1 when running under nexHEN on a PS5 (PS4 backward compatibility).
int gp_is_ps5(void);

// Title ID ("CUSA00024") of the running game on PS5, where the GoldHEN
// sys_sdk_proc_info call crashes. Returns 0 on success.
int gp_ps5_title_id(char *out, size_t size, const char **how);
