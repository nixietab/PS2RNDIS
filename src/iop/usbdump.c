/*
 * Diagnostic IOP module: records the USB descriptors of the most recently probed
 * device and returns the text to the EE over SIF RPC. It claims no device.
 */
#include "irx_imports.h"
#include "../common.h"

IRX_ID("usbdump", 1, 0);

static char report[REPORT_SIZE] __attribute__((aligned(64))); /* sent to the EE */
static char line[96];

/* Appends line to the report, starting over if it would not fit. */
static void add(void)
{
    printf("%s", line); /* also visible in emulator/udptty logs */
    if (strlen(report) + strlen(line) >= REPORT_SIZE)
        report[0] = '\0';
    strcpy(report + strlen(report), line);
}

/* usbd probe: describe the device and flag RNDIS and NCM interfaces. */
static int probe(int devId)
{
    u8 *d = NULL;

    report[0] = '\0';

    /* Read bytes only: descriptors can sit at unaligned addresses. */
    while ((d = sceUsbdScanStaticDescriptor(devId, d, 0)) != NULL) {
        if (d[1] == USB_DT_DEVICE) {
            sprintf(line, "DEVICE %02x%02x:%02x%02x\n", d[9], d[8], d[11], d[10]);
            add();
        } else if (d[1] == USB_DT_INTERFACE) {
            const char *tag = "";
            if ((d[5] == 0xe0 && d[6] == 1 && d[7] == 3) ||
                (d[5] == 0xef && d[6] == 4 && d[7] == 1) ||
                (d[5] == 0x02 && d[6] == 2 && d[7] == 0xff))
                tag = "<- RNDIS";
            else if (d[5] == 0x02 && d[6] == 0x0d)
                tag = "<- NCM";
            sprintf(line, " IF %d alt %d class %02x/%02x/%02x %s\n",
                    d[2], d[3], d[5], d[6], d[7], tag);
            add();
        } else if (d[1] == USB_DT_ENDPOINT) {
            sprintf(line, "   EP %02x attr %02x maxpkt %d\n",
                    d[2], d[3], d[4] | (d[5] << 8));
            add();
        }
    }
    return 0; /* only looking: don't claim the device */
}

static int ignore(int devId) { (void)devId; return 0; }

static sceUsbdLddOps ops = { NULL, NULL, "usbdump", probe, ignore, ignore };

static SifRpcDataQueue_t queue;
static SifRpcServerData_t server;
static int rpcbuf[16];

/* RPC handler: every call returns the current report. */
static void *serve(int fno, void *buf, int size)
{
    (void)fno; (void)buf; (void)size;
    return report;
}

static void rpc_thread(void *arg)
{
    (void)arg;
    sceSifInitRpc(0);
    sceSifSetRpcQueue(&queue, GetThreadId());
    sceSifRegisterRpc(&server, DUMP_RPC_ID, serve, rpcbuf, NULL, NULL, &queue);
    sceSifRpcLoop(&queue);
}

int _start(int argc, char *argv[])
{
    iop_thread_t t = {0};
    (void)argc; (void)argv;

    t.attr = TH_C;
    t.thread = rpc_thread;
    t.stacksize = 0x1000;
    t.priority = 40;
    StartThread(CreateThread(&t), NULL);

    return sceUsbdRegisterLdd(&ops) == 0 ? MODULE_RESIDENT_END : MODULE_NO_RESIDENT_END;
}
