/*
 * PhxNVMTLAlias.mm — Drop-in NVMTLDriver.bundle principal class subclassing
 *                    PhxMTLDevice with strict opt-in safety gates.
 *
 * ZERO Vulkan. ZERO RADV. ZERO libnvmtl_translate. ZERO libLLVM.
 */

#import "PhxMTLInternal.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool phx_nvmtl_is_denied_process(const char *prog)
{
    if (!prog || prog[0] == '\0') {
        return true;
    }
    errno = 0;
    FILE *f = fopen("/Library/GPUBundles/nvmtl-allow.txt", "r");
    if (!f) {
        /* Treat missing file or App-Sandbox EACCES/EPERM as not explicitly denied. */
        if (errno == ENOENT || errno == EACCES || errno == EPERM) {
            return false;
        }
        return true;
    }
    char line[256];
    bool denied = false;
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (!nl && !feof(f)) {
            /* Discard overlong line instead of splitting its tail into a new entry. */
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            continue;
        }
        if (nl) *nl = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#') continue;
        if (*p == '-') {
            ++p;
            while (*p == ' ' || *p == '\t') ++p;
            size_t len = strlen(p);
            while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
                p[--len] = '\0';
            }
            if (strcmp(p, prog) == 0) {
                denied = true;
                break;
            }
        }
    }
    fclose(f);
    return denied;
}

@interface NVMTLDevice : PhxMTLDevice
@end

@implementation NVMTLDevice

- (BOOL)phxShouldAllowCurrentProcess
{
    /* Global emergency kill-switch (recoverable from SSH or Ubuntu). */
    if (access("/Users/Shared/gpu/phx-native-off", F_OK) == 0) {
        return NO;
    }

    const char *me = getprogname();
    if (!me || me[0] == '\0') {
        return NO;
    }

    /* WindowServer safety gate: NEVER claim WindowServer unless explicitly opted in. */
    if (strcmp(me, "WindowServer") == 0 &&
        access("/Users/Shared/gpu/phx-native-windowserver", F_OK) != 0) {
        return NO;
    }

    /* Honor -<proc> deny entries from /Library/GPUBundles/nvmtl-allow.txt. */
    if (phx_nvmtl_is_denied_process(me)) {
        return NO;
    }

    return YES;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
    /* ALWAYS invoke [super initWithAcceleratorPort:port] first so MTLIOAccelDevice /
     * _MTLDevice initialize their dispatch queues before any early `return nil`
     * triggers -[MTLIOAccelDevice dealloc] -> -[_MTLDevice dealloc]. */
    return [super initWithAcceleratorPort:port];
}

@end
