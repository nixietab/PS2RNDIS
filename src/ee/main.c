/*
 * EE test program: loads the IOP modules, shows USB and RNDIS status on screen,
 * and runs the network test in ping.c
 */
#include <kernel.h>
#include <sifrpc.h>
#include <iopcontrol.h>
#include <loadfile.h>
#include <sbv_patches.h>
#include <debug.h>
#include <libpad.h>
#include <netman.h>
#include <string.h>
#include <unistd.h>
#include "../common.h"

extern unsigned char usbd_irx[], usbdump_irx[], netman_irx[], usbrndis_irx[];
extern unsigned int size_usbd_irx, size_usbdump_irx, size_netman_irx, size_usbrndis_irx;

static char report[REPORT_SIZE] __attribute__((aligned(64)));
static char shown[REPORT_SIZE];
static char padbuf[256] __attribute__((aligned(64)));

void ping_google(void);

/* Screen text for each RNDIS_* state */
static const char *const states[] = {
    "waiting for an RNDIS device", "setting up", "SET_CONFIGURATION failed",
    "RNDIS initialize failed", "MAC address query failed",
    "packet filter set failed", "link up", "USB receive failed",
};

/* Buttons currently held on pad 1 (bit set = pressed). */
static unsigned int buttons(void)
{
    struct padButtonStatus st;
    int state = padGetState(0, 0);

    if (state != PAD_STATE_STABLE && state != PAD_STATE_FINDCTP1)
        return 0;
    return padRead(0, 0, &st) ? 0xffff ^ st.btns : 0;
}

/* Runs an IOP module embedded in this ELF. Returns nonzero if it stayed loaded. */
static int load(void *irx, unsigned int size)
{
    int res = 0;
    return SifExecModuleBuffer(irx, size, 0, NULL, &res) >= 0 && res != 1;
}

int main(void)
{
    SifRpcClientData_t client = {0};
    static struct usbrndis_stats st, old_st;
    int tick = 0;
    unsigned int now, old = 0;

    SifInitRpc(0);
    while (!SifIopReset("", 0)) {}
    while (!SifIopSync()) {}
    SifInitRpc(0);
    sbv_patch_enable_lmb();

    init_scr();
    /* netman before usbrndis (import dependency). */
    if (!load(usbd_irx, size_usbd_irx) || !load(netman_irx, size_netman_irx)
        || !load(usbdump_irx, size_usbdump_irx) || !load(usbrndis_irx, size_usbrndis_irx)) {
        scr_printf("Module load failed.\n");
        SleepThread();
    }
    NetManInit();
    NetManSetMainIF("URN");

    /* Wait for usbdump's RPC server. */
    while (client.server == NULL) {
        if (SifBindRpc(&client, DUMP_RPC_ID, 0) < 0)
            SleepThread();
        usleep(10000);
    }

    SifLoadModule("rom0:SIO2MAN", 0, NULL);
    SifLoadModule("rom0:PADMAN", 0, NULL);
    padInit(0);
    padPortOpen(0, 0, padbuf);

    scr_printf("X: TCP reachability test via USB tethering\n");
    scr_printf("Plug in the phone, then enable USB tethering.\n");
    for (;;) {
        now = buttons();
        if (now & ~old & PAD_CROSS) {
            scr_clear();
            ping_google();
            scr_printf("X: ping again\n");
        }
        old = now;

        /* Redraw only when the descriptor report or the statistics change. */
        if (++tick >= 50) { /* check about once a second */
            tick = 0;
            SifCallRpc(&client, 0, 0, NULL, 0, report, sizeof(report), NULL, NULL);
            if (NetManIoctl(USBRNDIS_IOCTL_STATS, NULL, 0, &st, sizeof(st)) == 0
                && (memcmp(&st, &old_st, sizeof(st)) != 0 || strcmp(report, shown) != 0)) {
                old_st = st;
                strcpy(shown, report);
                scr_clear();
                scr_printf("%sRNDIS: %s (%d)\nstep %x status %x usb %d\nrsp %x len %d notify %d\nrx %d tx %d txerr %d (%d)\nX: TCP reachability test via USB tethering\n",
                           shown,
                           st.state >= 0 && st.state <= RNDIS_ERR_RX ? states[st.state] : "?",
                           st.state, st.step, st.status, st.usb_err, st.last_rtype, st.last_len,
                           st.notifications, st.rx_frames, st.tx_ok, st.tx_errors, st.tx_err);
            }
        }
        usleep(20000);
    }
}