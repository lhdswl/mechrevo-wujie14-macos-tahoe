#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int hold_sec = (argc > 1) ? atoi(argv[1]) : 0;

    // 1. Explicitly wake IODisplayWrangler so macOS exits DarkWake display-off state -> PhxAMDFB::displayPower(true)
    io_registry_entry_t wr = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/IODisplayWrangler");
    kern_return_t wkr = KERN_FAILURE;
    if (wr != MACH_PORT_NULL) {
        wkr = IORegistryEntrySetCFProperty(wr, CFSTR("IORequestIdle"), kCFBooleanFalse);
        IOObjectRelease(wr);
    }

    // 2. Declare local user activity assertion to keep display awake
    IOPMAssertionID aid = 0;
    IOReturn kr = IOPMAssertionDeclareUserActivity(CFSTR("WujieS0i3FullWake"), kIOPMUserActiveLocal, &aid);
    printf("phx_userwake: IODisplayWrangler=0x%x UserActivity=0x%x (id=%u, hold=%ds)\n", wkr, kr, aid, hold_sec);
    fflush(stdout);
    if (kr == kIOReturnSuccess && hold_sec > 0) {
        sleep((unsigned)hold_sec);
        IOPMAssertionRelease(aid);
    }
    return (wkr == KERN_SUCCESS || kr == kIOReturnSuccess) ? 0 : 1;
}
