// Hook installer for PS5 (nexHEN). hook.c calls it instead of the PS4 one.
#include "hook.h"
#include "log.h"
#include <string.h>
#include <pthread.h>
#include <orbis/libkernel.h>
#include <HDE64.h>          // decoder shipped with the GoldHEN Plugins SDK

#define JMP_ABS_LEN 14      // FF 25 00000000 <u64 address>
#define PROT_RWX    7

#define MAX_PATCHED 64
#define SLOT_SIZE   128
#define JMP_REL_LEN 5
// Trampolines must be within 2 GB of the library for a 5 byte jump, so they
// are mapped next to it (the plugin itself is loaded much further away).
static uint8_t *gp_pool;
static int g_slot_count, g_pool_ready;
static struct { uint8_t *start; size_t len; } g_patched[MAX_PATCHED];
static int g_patched_count;

static void write_jmp_abs(uint8_t *at, const void *dest)
{
    at[0] = 0xFF; at[1] = 0x25;
    memset(at + 2, 0, 4);
    uint64_t d = (uint64_t)dest;
    memcpy(at + 6, &d, 8);
}

static int fits_i32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

// PS5 can map system library code execute-only, so reading it crashes. Make the
// pages around p readable first. Returns 0 on success.
static int hook_unlock(const void *p)
{
    uint8_t *page = (uint8_t *)((uint64_t)p & ~0x3FFFULL);
    if (sceKernelMprotect(page, 0x8000, PROT_RWX) >= 0) return 0;
    int r = sceKernelMprotect(page, 0x4000, PROT_RWX);
    if (r >= 0 && (((uint64_t)p & 0x3FFF) <= 0x4000 - 64)) return 0;
    LOG("    mprotect failed for %p (0x%x)", p, r);
    return -1;
}

static uint8_t *follow_thunks(uint8_t *p)
{
    for (int i = 0; i < 4; i++) {
        if (hook_unlock(p) != 0) return NULL;
        if (p[0] == 0xE9) {                                  // jmp rel32
            int32_t rel; memcpy(&rel, p + 1, 4);
            p = p + 5 + rel;
        } else if (p[0] == 0xEB) {                           // jmp rel8
            p = p + 2 + (int8_t)p[1];
        } else if (p[0] == 0xFF && p[1] == 0x25) {           // jmp [rip+x]
            int32_t rel; memcpy(&rel, p + 2, 4);
            uint8_t *slot = p + 6 + rel;
            memcpy(&p, slot, 8);
        } else {
            break;
        }
    }
    return hook_unlock(p) == 0 ? p : NULL;
}

// Maps the trampoline pool near the target and checks that code in it runs.
static int pool_init(const uint8_t *near)
{
    if (g_pool_ready) return 0;
    for (int64_t dist = 0x1000000; !gp_pool && dist < 0x70000000; dist += 0x1000000) {
        for (int dir = 1; !gp_pool && dir >= -1; dir -= 2) {
            void *mem = NULL;
            uint64_t hint = ((uint64_t)near + dir * dist) & ~0x3FFFULL;
            if (sceKernelMmap((void *)hint, 16384, PROT_RWX, 0x1000 | 0x2, -1, 0, &mem) < 0 || !mem)
                continue;
            if (fits_i32((int64_t)((uint8_t *)mem - near))) gp_pool = mem;
            else sceKernelMunmap(mem, 16384);
        }
    }
    if (!gp_pool) { LOG("    trampoline pool: no memory near %p", (void *)near); return -1; }
    int pr = sceKernelMprotect(gp_pool, 16384, PROT_RWX);
    LOG("    trampoline pool mapped at %p (mprotect 0x%x)", (void *)gp_pool, pr);
    if (pr < 0) return -1;
    static const uint8_t ret42[] = { 0xB8, 42, 0, 0, 0, 0xC3 };
    memcpy(gp_pool, ret42, sizeof(ret42));
    LOG("    trampoline pool at %p: self test ...", (void *)gp_pool);
    int (*volatile fn)(void) = (int (*)(void))gp_pool;
    int r = fn();
    LOG("    trampoline pool self test returned %d", r);
    if (r != 42) return -1;
    g_slot_count = 1;               // slot 0 was used by the test
    g_pool_ready = 1;
    return 0;
}

static int overlaps(uint8_t *t, size_t len)
{
    for (int i = 0; i < g_patched_count; i++)
        if (t < g_patched[i].start + g_patched[i].len && g_patched[i].start < t + len)
            return 1;
    return 0;
}

static void remember_patch(uint8_t *t, size_t len)
{
    if (g_patched_count < MAX_PATCHED) {
        g_patched[g_patched_count].start = t;
        g_patched[g_patched_count].len = len;
        g_patched_count++;
    }
}

static int install_locked(hook_rec *h, void *func, void *hook_fn, const char **why)
{
    memset(h, 0, sizeof(*h));
    *why = "";
    if (!func || !hook_fn) { *why = "null address"; return -1; }
    if (pool_init(func) != 0) { *why = "no trampoline pool"; return -1; }
    if (hook_unlock(func) != 0) { *why = "cannot unlock code"; return -1; }
    if (g_slot_count >= 16384 / SLOT_SIZE) { *why = "trampoline pool full"; return -1; }

    uint8_t *slot = gp_pool + (size_t)g_slot_count * SLOT_SIZE;
    uint8_t *t = (uint8_t *)func;
    uint8_t *orig;
    size_t len = JMP_REL_LEN;

    if (t[0] == 0xE9 && (t[5] == 0xCC || t[5] == 0x90)) {   // export stub: nothing to copy
        int32_t rel; memcpy(&rel, t + 1, 4);
        orig = t + 5 + rel;
    } else {
        t = follow_thunks(t);
        if (!t) { *why = "cannot unlock code"; return -1; }
        uint8_t *copy = slot + 16;
        len = 0;
        while (len < JMP_REL_LEN) {
            hde64s hs;
            unsigned n = hde64_disasm(t + len, &hs);
            if (hs.flags & F_ERROR) { *why = "undecodable prologue"; return -1; }
            if (hs.opcode == 0xC3 || hs.opcode == 0xC2 || hs.opcode == 0xCC)
                                    { *why = "function too short"; return -1; }
            memcpy(copy + len, t + len, n);
            int64_t delta = (int64_t)(t - copy);
            if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5) {
                size_t imm = (hs.flags & F_IMM8) ? 1 : (hs.flags & F_IMM16) ? 2 :
                             (hs.flags & F_IMM32) ? 4 : (hs.flags & F_IMM64) ? 8 : 0;
                size_t dpos = len + n - imm - 4;
                int32_t d; memcpy(&d, copy + dpos, 4);
                int64_t nd = (int64_t)d + delta;
                if (!fits_i32(nd)) { *why = "rip-relative out of range"; return -1; }
                int32_t d32 = (int32_t)nd; memcpy(copy + dpos, &d32, 4);
            } else if (hs.flags & F_RELATIVE) {
                if (!(hs.opcode == 0xE8 || hs.opcode == 0xE9 ||
                      (hs.opcode == 0x0F && (hs.opcode2 & 0xF0) == 0x80)))
                                    { *why = "short branch in prologue"; return -1; }
                int32_t r; memcpy(&r, copy + len + n - 4, 4);
                int64_t nr = (int64_t)r + delta;
                if (!fits_i32(nr)) { *why = "branch out of range"; return -1; }
                int32_t r32 = (int32_t)nr; memcpy(copy + len + n - 4, &r32, 4);
            }
            len += n;
        }
        write_jmp_abs(copy + len, t + len);
        orig = copy;
    }

    if ((uint64_t)t & 7)                        { *why = "target not aligned"; return -1; }
    if (overlaps(t, len))                       { *why = "overlaps another hook"; return -1; }
    int64_t dist = (int64_t)(slot - (t + JMP_REL_LEN));
    if (!fits_i32(dist))                        { *why = "trampoline out of range"; return -1; }
    write_jmp_abs(slot, hook_fn);
    if (sceKernelMprotect(t, 8, PROT_RWX) < 0)  { *why = "mprotect failed"; return -1; }

    g_slot_count++;
    memcpy(h->saved, t, 8);
    h->target = t;
    h->orig = orig;                  // must be valid before the game can reach the hook
    h->patched = JMP_REL_LEN;

    uint64_t word; memcpy(&word, t, 8);
    uint8_t *w = (uint8_t *)&word;
    int32_t d32 = (int32_t)dist;
    w[0] = 0xE9; memcpy(w + 1, &d32, 4);
    __atomic_store_n((uint64_t *)t, word, __ATOMIC_SEQ_CST);   // one write, never half done
    remember_patch(t, len);
    return 0;
}

int hook_install_ps5(hook_rec *h, void *func, void *hook_fn, const char **why)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    int r = install_locked(h, func, hook_fn, why);
    pthread_mutex_unlock(&lock);
    return r;
}

void hook_remove_ps5(hook_rec *h)
{
    if (!h->orig) return;
    uint64_t word; memcpy(&word, h->saved, 8);
    sceKernelMprotect(h->target, 8, PROT_RWX);
    __atomic_store_n((uint64_t *)h->target, word, __ATOMIC_SEQ_CST);
    h->orig = NULL;
}
