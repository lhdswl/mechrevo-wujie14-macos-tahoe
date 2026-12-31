/*
 * ninpia_userwake.c — Clean-room macOS IODisplayWrangler & IOPMUserActive wake helper.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int holdSec = (argc > 1) ? atoi(argv[1]) : 0;

    io_registry_entry_t wr = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/IODisplayWrangler");
    kern_return_t wkr = KERN_FAILURE;
    if (wr != MACH_PORT_NULL) {
        wkr = IORegistryEntrySetCFProperty(wr, CFSTR("IORequestIdle"), kCFBooleanFalse);
        IOObjectRelease(wr);
    }

    IOPMAssertionID aid = 0;
    IOReturn kr = IOPMAssertionDeclareUserActivity(CFSTR("NinpiaS0i3FullWake"), kIOPMUserActiveLocal, &aid);
    printf("ninpia_userwake: wrangler=0x%x user_act=0x%x (id=%u, hold=%ds)\n", wkr, kr, aid, holdSec);
    fflush(stdout);
    if (kr == kIOReturnSuccess && holdSec > 0) {
        sleep((unsigned)holdSec);
        IOPMAssertionRelease(aid);
    }
    return (wkr == KERN_SUCCESS || kr == kIOReturnSuccess) ? 0 : 1;
}
