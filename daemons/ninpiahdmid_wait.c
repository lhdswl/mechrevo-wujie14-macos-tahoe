/*
 * ninpiahdmid_wait.c — Zero-fork idle watcher for 4-head external display hotplug.
 *
 * Polls debug.ninpia_fb{1,2,3}_hw via sysctlbyname() (0.0% idle CPU, zero GPU wake,
 * <1 ms SIGTERM exit so macOS reboots never hit shutdown_stall).
 *
 * Usage: ninpiahdmid_wait <head_idx> <hw_mask> <off_file> [interval_ms]
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t gStop = 0;

static void on_sig(int sig) {
    (void)sig;
    gStop = 1;
}

static int read_sysctl_i32(const char *name, int32_t *out) {
    int32_t v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0)
        return -1;
    *out = v;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <head_idx> <hw_mask> <off_file> [interval_ms]\n", argv[0]);
        return 64;
    }

    const int head = atoi(argv[1]);
    const uint32_t mask = (uint32_t)strtoul(argv[2], NULL, 0);
    const char *offFile = argv[3];
    long intervalMs = (argc >= 5) ? atol(argv[4]) : 2500L;
    if (intervalMs < 200L) intervalMs = 200L;
    if (intervalMs > 10000L) intervalMs = 10000L;

    struct sigaction sa;
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    char hwOid[48];
    snprintf(hwOid, sizeof(hwOid), "debug.ninpia_fb%d_hw", (head >= 1 && head <= 3) ? head : 1);

    struct timespec ts;
    ts.tv_sec = intervalMs / 1000L;
    ts.tv_nsec = (intervalMs % 1000L) * 1000000L;

    while (!gStop) {
        if (offFile[0] != '\0' && access(offFile, F_OK) == 0)
            return 2;
        int32_t hw = -1;
        if (read_sysctl_i32(hwOid, &hw) != 0 || hw < 0)
            return 0;
        /* Wake immediately if any watched HPD/OTG bit OR head-online bit (0x40) is set */
        if (((uint32_t)hw & (mask | 0x40u)) != 0u)
            return 0;
        if (nanosleep(&ts, NULL) != 0 && errno == EINTR && gStop)
            break;
    }
    return 143;
}
