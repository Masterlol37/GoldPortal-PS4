#include "platform.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <orbis/libkernel.h>

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

int gp_is_ps5(void)
{
    static int cached = -1;
    if (cached < 0) cached = exists("/data/nexHEN");
    return cached;
}

int gp_ps5_title_id(char *out, size_t size, const char **how)
{
    OrbisAppInfo info;
    memset(&info, 0, sizeof(info));
    if (sceKernelGetAppInfo(getpid(), &info) == 0 && strncmp(info.TitleId, "CUSA", 4) == 0) {
        snprintf(out, size, "%.9s", info.TitleId);
        *how = "sceKernelGetAppInfo";
        return 0;
    }
    // Fallback: files only one of the games ships.
    *how = "game files";
    if (exists("/app0/archives/toycollectionimages.pak")) {
        snprintf(out, size, "CUSA00024");
        return 0;
    }
    if (exists("/app0/misc/ui_collection_traps.arc")) {
        snprintf(out, size, "CUSA00697");
        return 0;
    }
    *how = "not detected";
    return -1;
}
