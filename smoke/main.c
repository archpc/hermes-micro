#include <stdio.h>
#include <stdlib.h>
#include <gccore.h>

static void *xfb = NULL;
static GXRModeObj *rmode = NULL;

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    SYS_STDIO_Report(true);
    VIDEO_Init();
    rmode = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight,
                 rmode->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE) {
        VIDEO_WaitVSync();
    }

    int ios_ver = IOS_GetVersion();
    unsigned int mem1_free = (unsigned int)((char *)SYS_GetArena1Hi() - (char *)SYS_GetArena1Lo());
    unsigned int mem2_free = (unsigned int)((char *)SYS_GetArena2Hi() - (char *)SYS_GetArena2Lo());

    printf("\x1b[2;0H");
    printf("HERMES/MICRO SMOKE TEST OK\n");
    printf("IOS: %d | MEM1 arena: %u B | MEM2 arena: %u B\n",
           ios_ver, mem1_free, mem2_free);
    fflush(stdout);

    for (int i = 0; i < 60; i++) {
        VIDEO_WaitVSync();
    }

    SYS_ResetSystem(SYS_POWEROFF_STANDBY, 0, 0);
    return 0;
}
