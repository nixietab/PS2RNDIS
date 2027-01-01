/*
 * USB tethering (RNDIS host) driver for the PS2 IOP. It registers with NETMAN
 * as a network interface, so lwIP on the EE uses the phone as it would SMAP.
 *
 * Execution contexts:
 *   usbd callbacks  probe, attach, detach, transfer completions (never block)
 *   device_thread   RNDIS setup, then receive
 *   tx_thread       transmit
 * Bulk IN and OUT keep several transfers queued so the bus does not sit idle.
 *
 * usbd drops pending transfers on unplug WITHOUT calling their callbacks, so no
 * wait or allocation may depend on a completion arriving. Each attach or detach
 * changes `session`; work that belongs to an old session is abandoned.
 *
 * Bring-up follows Linux's rndis_host: SET_CONFIGURATION, INITIALIZE,
 * QUERY (MAC address), SET (packet filter). No RESET or HALT up front.
 *
 * IOP event flags: ClearEventFlag(ef, bits) does ef &= bits, so pass ~bit to
 * clear a bit.
 */
#include "irx_imports.h"
#include "../common.h"

IRX_ID("usbrndis", 1, 3);

#define MSG_PACKET    0x00000001
#define MSG_INIT      0x00000002
#define MSG_HALT      0x00000003
#define MSG_QUERY     0x00000004
#define MSG_SET       0x00000005
#define MSG_RESET     0x00000006
#define MSG_INDICATE  0x00000007
#define MSG_KEEPALIVE 0x00000008
#define MSG_DONE      0x80000000

#define OID_PACKET_FILTER 0x0001010E
#define OID_PERMANENT_MAC 0x01010101
#define OID_CURRENT_MAC   0x01010102
#define PACKET_FILTER     0x0F /* directed | multicast | all-multicast | broadcast */

#define HDR_LEN   44   /* REMOTE_NDIS_PACKET_MSG header */
/* Ethernet frame size limits, without FCS */
#define FRAME_MIN 14
#define FRAME_MAX 1514
/* usbd rejects a buffer that touches three 4K pages; 4096 bytes never does. */
#define RX_SIZE   4096
#define CTRL_SIZE 1025 /* RNDIS requires the reply buffer to be at least this big */
#define RXQ 4 /* bulk IN transfers queued at once (power of two, max 4) */
#define TXQ 2 /* bulk OUT transfers queued at once */
/* Largest transfer the device may send us. A device that aggregates packets
 * can use all of it. If a device misbehaves, try (HDR_LEN + FRAME_MAX). */
#define MAX_XFER RX_SIZE
/* A transfer tag packs a sequence or session number above a 2-bit index. */
#define TAG_MASK 0x3fffffff

#define EV_DONE    1
#define EV_KICK    2
#define EV_XMIT    4
#define EV_TIMEOUT 8
#define MS_TICKS   36864
#define CTRL_TIMEOUT_MS 3000
#define RESP_TRIES 100 /* x 20 ms */

#define USB_ENDPOINT_HALT 0

/* One control-transfer channel (per thread). seq identifies the in-flight transfer. */
struct chan {
    int ev;
    const int id;
    volatile int seq, result, count;
};

struct device {
    int id, config, ifnum, maxpkt_out, maxpkt_intr, in_addr, out_addr;
    int ctrl, in, out, intr;
};

static struct device dev = { .id = -1 };
static volatile int session;
static volatile int link_up;
static volatile int state;
static int netif_id;
static u8 mac[6];
static u32 request_id;
/* One control channel per thread, never shared. */
static struct chan ctl = { .ev = -1, .id = 0 };
static struct chan txctl = { .ev = -1, .id = 1 };
static struct chan *const chans[] = { &ctl, &txctl };
static int rx_ev = -1, tx_ev = -1;
static int wake_ev = -1;
static int xmit_ev = -1;

static u8 ctrl_buf[1088] __attribute__((aligned(64)));
static volatile int step, last_status = -1, usb_err, last_rtype, last_len;
static volatile int n_rx, n_tx, n_txerr, n_notify, notify_pending;
static volatile int tx_err;
static u8 rxq_buf[RXQ][RX_SIZE] __attribute__((aligned(64)));
static volatile int rxq_res[RXQ], rxq_len[RXQ], rxq_done[RXQ];
/* Header + frame + pad byte, rounded to keep 64-byte alignment per slot. */
static u8 txq_buf[TXQ][(HDR_LEN + FRAME_MAX + 2 + 63) & ~63] __attribute__((aligned(64)));
static volatile int txq_res[TXQ], txq_done[TXQ];
static int tx_head, tx_pending, tx_session = -1;
static u8 intr_buf[64] __attribute__((aligned(64)));

/* Byte accesses: packed RNDIS fields may be unaligned. */
static u32 get32(const u8 *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

static void put32(u8 *p, u32 v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static void dump(const char *tag, const u8 *p, int n)
{
    int i;

    printf("usbrndis: %s len %d:", tag, n);
    for (i = 0; i < n && i < 24; i++)
        printf(" %02x", p[i]);
    printf("\n");
}

static void set_event(int ev, u32 bits)
{
    if (QueryIntrContext())
        iSetEventFlag(ev, bits);
    else
        SetEventFlag(ev, bits);
}

static void done(int result, int count, void *arg)
{
    u32 tag = (u32)arg;
    struct chan *c = chans[tag & 3];

    if ((tag >> 2) != ((u32)c->seq & TAG_MASK))
        return; /* completion of an abandoned transfer */
    c->result = result;
    c->count = count;
    set_event(c->ev, EV_DONE);
}

static unsigned int timeout_cb(void *arg)
{
    set_event(((struct chan *)arg)->ev, EV_TIMEOUT);
    return 0;
}

/*
 * Blocking control transfer on channel c. Returns the byte count, or -1 on
 * error, timeout or end of session s. usb_err keeps the reason: usbd's result
 * code, or -2 for a timeout.
 */
static int control(struct chan *c, int s, int reqtype, int request, int value, int index,
                   void *data, int len, int timeout_ms)
{
    UsbDeviceRequest r;
    iop_sys_clock_t clk;
    u32 bits, tag;
    int rc, ret;

    r.requesttype = reqtype;
    r.request = request;
    r.value = value;
    r.index = index;
    r.length = len;

    /* Clear old flags before testing the session, so that a kick arriving
     * after the test still wakes the wait below. */
    ClearEventFlag(c->ev, ~(EV_DONE | EV_TIMEOUT | EV_KICK));
    if (s != session)
        return -1;
    tag = (((u32)++c->seq & TAG_MASK) << 2) | c->id;
    if ((rc = sceUsbdTransferPipe(dev.ctrl, data, len, &r, done, (void *)tag)) != USB_RC_OK) {
        usb_err = rc;
        return -1;
    }
    clk.hi = 0;
    clk.lo = timeout_ms * MS_TICKS;
    SetAlarm(&clk, timeout_cb, c);
    for (;;) {
        WaitEventFlag(c->ev, EV_DONE | EV_KICK | EV_TIMEOUT, WEF_OR, &bits);
        if (bits & EV_DONE) { /* check first: a finished transfer is valid even if the device left since */
            usb_err = c->result;
            ret = c->result == USB_RC_OK ? c->count : -1;
            break;
        }
        if (s != session) { ret = -1; break; }
        if (bits & EV_TIMEOUT) { usb_err = -2; ret = -1; break; }
        ClearEventFlag(c->ev, ~EV_KICK); /* stale kick, same session */
    }
    CancelAlarm(timeout_cb, c);
    c->seq++; /* whatever completes from now on is stale */
    return ret;
}

static void clear_halt(struct chan *c, int s, int ep_addr)
{
    control(c, s, USB_DIR_OUT | USB_RECIP_ENDPOINT, USB_REQ_CLEAR_FEATURE, USB_ENDPOINT_HALT,
            ep_addr, ctrl_buf, 0, CTRL_TIMEOUT_MS);
}

/* SEND_ENCAPSULATED_COMMAND (request 0x00) */
static int send_command(int s, const void *msg, int len)
{
    return control(&ctl, s, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0x00, 0, dev.ifnum,
                   (void *)msg, len, CTRL_TIMEOUT_MS);
}

/* Static buffer: a timed-out transfer cannot be cancelled, so usbd may still read it. */
static void keepalive_reply(int s, u32 rid)
{
    static u8 reply[16] __attribute__((aligned(4)));

    memset(reply, 0, sizeof(reply));
    put32(reply, MSG_KEEPALIVE | MSG_DONE);
    put32(reply + 4, sizeof(reply));
    put32(reply + 8, rid); /* status at +12 stays 0 */
    send_command(s, reply, sizeof(reply));
}

/* Fetch a device-initiated control message and answer keepalives. */
static void service_control(int s)
{
    int n = control(&ctl, s, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0x01, 0,
                    dev.ifnum, ctrl_buf, CTRL_SIZE, 1000);

    if (n >= 12 && get32(ctrl_buf) == MSG_KEEPALIVE)
        keepalive_reply(s, get32(ctrl_buf + 8));
}

/*
 * Send the command in ctrl_buf and fetch its reply into ctrl_buf.
 * Progress is recorded as (message type << 8) | STEP_*.
 */
static int rndis_command(int s)
{
    u32 type = get32(ctrl_buf), id = ++request_id;
    int len = get32(ctrl_buf + 4), n, tries;

    put32(ctrl_buf + 8, id);
    last_status = -1;
    last_rtype = 0;
    last_len = 0;
    /* SEND_ENCAPSULATED_COMMAND */
    if (send_command(s, ctrl_buf, len) < 0) {
        step = (type << 8) | STEP_SEND_FAIL;
        return -1;
    }
    step = (type << 8) | STEP_SENT;

    /*
     * Poll with GET_ENCAPSULATED_RESPONSE, like rndis_host. A Linux gadget
     * STALLs the request until the reply is queued, so a stall (usb 4) only
     * means "not yet".
     */
    for (tries = 0; tries < RESP_TRIES && s == session; tries++) {
        u32 rtype, rid;

        DelayThread(tries ? 20000 : 10000);
        memset(ctrl_buf, 0, 32);
        n = control(&ctl, s, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0x01, 0, dev.ifnum,
                    ctrl_buf, CTRL_SIZE, 1000);
        if (n < 0) {
            last_len = -1;
            continue;
        }
        last_len = n;
        if (n < 12)
            continue;
        rtype = get32(ctrl_buf);
        rid = get32(ctrl_buf + 8);
        last_rtype = (int)rtype;

        /* RESET_CMPLT is type, len, status, addressing-reset: it has no request ID. */
        if (rtype == (type | MSG_DONE) && (type == MSG_RESET || rid == id)) {
            last_status = get32(ctrl_buf + (type == MSG_RESET ? 8 : 12));
            step = (type << 8) | (last_status == 0 ? STEP_REPLY_OK : STEP_REPLY_ERR);
            if (last_status != 0)
                dump("command refused", ctrl_buf, n);
            return last_status == 0 ? n : -1;
        }

        if (rtype == MSG_KEEPALIVE) {
            keepalive_reply(s, rid);
        } else if (rtype != MSG_INDICATE) {
            /* Stale or unexpected reply: keep it visible and keep polling. */
            last_status = (int)rtype;
            dump("unexpected reply", ctrl_buf, n);
        }
    }
    if (s == session) {
        step = (type << 8) | STEP_TIMEOUT;
        printf("usbrndis: no reply to msg %d (usb %d)\n", (int)type, usb_err);
    }
    return -1;
}

/* HALT has no reply in the RNDIS spec. */
static void rndis_halt(int s)
{
    static u8 msg[12] __attribute__((aligned(4)));

    memset(msg, 0, sizeof(msg));
    put32(msg, MSG_HALT);
    put32(msg + 4, sizeof(msg));
    put32(msg + 8, ++request_id);
    send_command(s, msg, sizeof(msg));
}

/* RESET has a reply (unlike HALT) and is used for recovery. */
static int rndis_reset(int s)
{
    memset(ctrl_buf, 0, 12);
    put32(ctrl_buf, MSG_RESET);
    put32(ctrl_buf + 4, 12);
    return rndis_command(s);
}

static int rndis_init(int s)
{
    memset(ctrl_buf, 0, 24);
    put32(ctrl_buf, MSG_INIT);
    put32(ctrl_buf + 4, 24);
    put32(ctrl_buf + 12, 1);        /* major version 1 (minor 0 at +16) */
    put32(ctrl_buf + 20, MAX_XFER); /* largest transfer we accept */
    return rndis_command(s) >= 40 ? 0 : -1;
}

/* Reads the MAC address into mac[], trying the permanent one first. */
static int rndis_query_mac(int s)
{
    static const u32 oids[] = { OID_PERMANENT_MAC, OID_CURRENT_MAC };
    u32 len, off;
    int n, i;

    for (i = 0; i < (int)(sizeof(oids) / sizeof(oids[0])); i++) {
        /* Linux sends a 48-byte input buffer for MAC queries (ActiveSync quirk). */
        memset(ctrl_buf, 0, 76);
        put32(ctrl_buf, MSG_QUERY);
        put32(ctrl_buf + 4, 76);
        put32(ctrl_buf + 12, oids[i]);
        put32(ctrl_buf + 16, 48);
        put32(ctrl_buf + 20, 20);
        n = rndis_command(s);
        if (n < 24)
            continue;
        len = get32(ctrl_buf + 16);
        off = get32(ctrl_buf + 20); /* counted from the request ID at byte 8 */
        if (len < 6 || n < 14 || off > (u32)n - 14)
            continue;
        memcpy(mac, ctrl_buf + 8 + off, 6);
        return 0;
    }
    return -1;
}

/* Sets the packet filter, which lets the device start passing frames. */
static int rndis_set_filter(int s)
{
    memset(ctrl_buf, 0, 32);
    put32(ctrl_buf, MSG_SET);
    put32(ctrl_buf + 4, 32);
    put32(ctrl_buf + 12, OID_PACKET_FILTER);
    put32(ctrl_buf + 16, 4);
    put32(ctrl_buf + 20, 20); /* offset from RequestId at byte 8 */
    put32(ctrl_buf + 28, PACKET_FILTER);
    return rndis_command(s) >= 16 ? 0 : -1;
}

/* One bring-up attempt. set_config selects SET_CONFIGURATION (first attempt)
 * or RNDIS RESET (retries). Returns the resulting RNDIS_* state. */
static int bring_up(int s, int set_config)
{
    /* SET_CONFIGURATION: usbd only does this by itself for hubs. */
    if (set_config) {
        int rc = control(&ctl, s, USB_DIR_OUT | USB_RECIP_DEVICE, USB_REQ_SET_CONFIGURATION, dev.config,
                         0, ctrl_buf, 0, CTRL_TIMEOUT_MS);
        step = rc < 0 ? 0xC0 : 0xC1; /* not fatal: it may already be configured */
        DelayThread(100000);
    } else {
        /* Recovery path: reset RNDIS state machine before re-initializing. */
        rndis_reset(s);
        DelayThread(100000);
    }
    if (rndis_init(s) < 0)
        return RNDIS_ERR_INIT;
    if (rndis_query_mac(s) < 0)
        return RNDIS_ERR_MAC;
    if (rndis_set_filter(s) < 0)
        return RNDIS_ERR_FILTER;
    return RNDIS_UP;
}

/*
 * Status (interrupt) endpoint: "response available" notifications. Command
 * replies are polled, but like Linux/lrndis we keep the endpoint serviced so the
 * device can queue the next one. lrndis sends an 8-byte notification for every
 * command response. The transfer length is the endpoint's packet size, so the
 * transfer ends on the first packet.
 */
static void intr_done(int result, int count, void *arg)
{
    int s = (int)arg;
    (void)count;
    if (s != session || dev.intr < 0)
        return;
    /* Do not re-arm after an error: a halted endpoint would loop forever.
     * Command replies are polled, so losing notifications is not fatal. */
    if (result != USB_RC_OK)
        return;
    n_notify++;
    notify_pending = 1;
    set_event(rx_ev, EV_DONE);
    /* Re-arm while the session is active. Do NOT block here (usbd callback). */
    if (s == session && dev.intr >= 0)
        sceUsbdTransferPipe(dev.intr, intr_buf, dev.maxpkt_intr, NULL, intr_done, arg);
}

static void receive(const u8 *p, int left)
{
    while (left >= HDR_LEN) {
        u32 msg = get32(p + 4), off = get32(p + 8), len = get32(p + 12);
        void *pkt, *payload;

        if (get32(p) != MSG_PACKET || msg < HDR_LEN || msg > (u32)left)
            return;
        /* off is counted from byte 8; checked so the sum cannot overflow */
        if (off <= msg - 8 && len <= msg - 8 - off && len >= FRAME_MIN && len <= FRAME_MAX
            && (pkt = NetManNetProtStackAllocRxPacket(len, &payload)) != NULL) {
            memcpy(payload, p + 8 + off, len);
            NetManNetProtStackEnQRxPacket(pkt);
            n_rx++;
        }
        p += msg;
        left -= msg;
    }
}

static void tx_done(int result, int count, void *arg)
{
    u32 tag = (u32)arg;
    int i = tag & 3;

    (void)count;
    if ((tag >> 2) != ((u32)session & TAG_MASK))
        return;
    txq_res[i] = result;
    txq_done[i] = 1;
    set_event(tx_ev, EV_DONE);
}

/*
 * Collect finished transmits, oldest first, waiting until at most `keep` remain.
 * After an error, wait for the whole queue, then recover. Failed frames are
 * dropped (TCP retransmits them).
 * No timeout: usbd cannot cancel a queued transfer. A detach wakes us.
 */
static void tx_reap(int s, int keep)
{
    int failed = 0, stalled = 0;
    u32 bits;

    while (s == session && tx_pending > 0) {
        int i = tx_head;

        if (!txq_done[i]) {
            if (tx_pending <= keep && !failed)
                break;
            WaitEventFlag(tx_ev, EV_DONE | EV_KICK, WEF_OR | WEF_CLEAR, &bits);
            continue;
        }
        if (txq_res[i] == USB_RC_OK) {
            n_tx++;
        } else {
            failed = 1;
            if (txq_res[i] == USB_RC_STALL)
                stalled = 1;
            tx_err = txq_res[i];
            n_txerr++;
        }
        tx_head = (i + 1) % TXQ;
        tx_pending--;
    }
    if (stalled && s == session)
        clear_halt(&txctl, s, dev.out_addr);
}

/* Wrap a frame in an RNDIS packet message and queue it on bulk OUT. */
static void send_frame(int s, const void *frame, int len)
{
    int total = HDR_LEN + len; /* RNDIS message length */
    int wire = total;          /* bytes put on the bus */
    int i, rc;
    u8 *buf;

    if (s != tx_session) { /* transfers of the old device are gone */
        tx_session = s;
        tx_head = tx_pending = 0;
    }
    tx_reap(s, TXQ - 1); /* make sure one buffer is free */
    if (s != session)
        return;

    i = (tx_head + tx_pending) % TXQ;
    buf = txq_buf[i];
    memset(buf, 0, HDR_LEN);
    put32(buf, MSG_PACKET);
    put32(buf + 4, total);
    put32(buf + 8, HDR_LEN - 8);
    put32(buf + 12, len);
    memcpy(buf + HDR_LEN, frame, len);
    /*
     * The transfer must end with a short packet. Like Linux's rndis_host, add
     * one zero byte (outside the RNDIS message) instead of sending a ZLP.
     */
    if (dev.maxpkt_out > 0 && (wire % dev.maxpkt_out) == 0)
        buf[wire++] = 0;

    txq_done[i] = 0;
    rc = sceUsbdTransferPipe(dev.out, buf, wire, NULL, tx_done,
                             (void *)((((u32)s & TAG_MASK) << 2) | i));
    if (rc != USB_RC_OK) {
        tx_err = rc;
        n_txerr++;
        return;
    }
    tx_pending++;
}

static void drain_tx(void)
{
    void *frame;
    int len;

    while ((len = NetManTxPacketNext(&frame)) > 0) {
        int s = session, send = link_up && len <= FRAME_MAX;

        if (send)
            send_frame(s, frame, len); /* copies before it blocks */
        NetManTxPacketDeQ();           /* dropped if there is no link */
    }
}

static void tx_thread(void *arg)
{
    u32 bits;

    (void)arg;
    for (;;) {
        WaitEventFlag(xmit_ev, EV_XMIT, WEF_OR, &bits);
        ClearEventFlag(xmit_ev, ~EV_XMIT);
        drain_tx();
    }
}

static void rx_done(int result, int count, void *arg)
{
    u32 tag = (u32)arg;
    int i = tag & 3;

    if ((tag >> 2) != ((u32)session & TAG_MASK))
        return;
    rxq_res[i] = result;
    rxq_len[i] = count;
    rxq_done[i] = 1;
    set_event(rx_ev, EV_DONE);
}

static int rx_submit(int s, int i)
{
    int rc;

    rxq_done[i] = 0;
    rc = sceUsbdTransferPipe(dev.in, rxq_buf[i], RX_SIZE, NULL, rx_done,
                             (void *)((((u32)s & TAG_MASK) << 2) | i));
    if (rc != USB_RC_OK)
        usb_err = rc;
    return rc;
}

/* Receive until the session ends, or 16 failed rounds with no successful transfer. */
static void rx_loop(int s)
{
    int errors = 0;
    u32 bits;

    while (s == session && errors < 16) {
        int head = 0, pending = 0, failed = 0, stalled = 0;

        while (pending < RXQ && rx_submit(s, pending) == USB_RC_OK)
            pending++;
        if (!pending)
            failed = 1;

        /* usbd completes the transfers of an endpoint in submission order */
        while (pending && s == session) {
            if (notify_pending) {
                notify_pending = 0;
                service_control(s);
                continue;
            }
            if (!rxq_done[head]) {
                WaitEventFlag(rx_ev, EV_DONE | EV_KICK, WEF_OR | WEF_CLEAR, &bits);
                continue;
            }
            rxq_done[head] = 0;
            if (rxq_res[head] == USB_RC_OK) {
                errors = 0;
                receive(rxq_buf[head], rxq_len[head]);
            } else {
                failed = 1;
                usb_err = rxq_res[head];
                if (rxq_res[head] == USB_RC_STALL)
                    stalled = 1;
            }
            /* after a failure, drain the queue before restarting it */
            if (failed || rx_submit(s, head) != USB_RC_OK) {
                failed = 1;
                pending--;
            }
            head = (head + 1) % RXQ;
        }
        if (failed && s == session) {
            errors++;
            if (stalled)
                clear_halt(&ctl, s, dev.in_addr);
            DelayThread(10000);
        }
    }
}

/* Setup then receive; retry on failure until the session ends. */
static void run_session(int s)
{
    int result, attempt;

    if (dev.intr >= 0)
        sceUsbdTransferPipe(dev.intr, intr_buf, dev.maxpkt_intr, NULL, intr_done, (void *)s);

    while (s == session) {
        state = RNDIS_STARTING;
        /* The phone is still reconfiguring itself right after tethering is switched on. */
        DelayThread(500000);
        result = RNDIS_STARTING;
        for (attempt = 0; attempt < 3; attempt++) {
            result = bring_up(s, attempt == 0);
            if (s != session)
                return;
            state = result;
            printf("usbrndis: attempt %d state %d step %x usb %d\n", attempt, result, step,
                   usb_err);
            if (result == RNDIS_UP)
                break;
            DelayThread(1000000);
        }
        if (result != RNDIS_UP) {
            rndis_halt(s); /* leave the device's RNDIS state clean for the next round */
            DelayThread(2000000);
            continue;
        }

        usb_err = 0; /* forget errors from earlier attempts */
        link_up = 1;
        NetManToggleNetIFLinkState(netif_id, NETMAN_NETIF_ETH_LINK_STATE_UP);

        notify_pending = 0;
        rx_loop(s);

        link_up = 0;
        NetManToggleNetIFLinkState(netif_id, NETMAN_NETIF_ETH_LINK_STATE_DOWN);
        if (s == session)
            state = RNDIS_ERR_RX;
        DelayThread(1000000);
    }
}

static void device_thread(void *arg)
{
    int last = 0;
    u32 bits;

    (void)arg;
    step = 0xA3; /* device thread running */
    for (;;) {
        int s = session;

        if (s != last && dev.id >= 0) {
            last = s;
            step = 0xB7; /* device thread got attach */
            run_session(s);
        } else {
            if (dev.id < 0)
                step = 0xA2; /* detached, waiting */
            last = s;
            WaitEventFlag(wake_ev, EV_KICK, WEF_OR | WEF_CLEAR, &bits);
        }
    }
}

struct found {
    int config, ifnum;
    UsbEndpointDescriptor *in, *out, *intr;
};

/* Find an RNDIS control interface and its companion data interface. */
static int find_rndis(int devId, struct found *f)
{
    u8 *d = NULL;
    int section = 0; /* 1 = in the control interface, 2 = in the data interface */
    int config = 0;

    memset(f, 0, sizeof(*f));
    f->ifnum = -1;
    while ((d = sceUsbdScanStaticDescriptor(devId, d, 0)) != NULL) {
        if (d[1] == USB_DT_CONFIG) {
            if (f->in != NULL && f->out != NULL)
                break; /* complete: ignore later configurations */
            /* never mix interfaces or endpoints of two configurations */
            config = d[5];
            f->ifnum = -1;
            f->in = f->out = f->intr = NULL;
            section = 0;
        } else if (d[1] == USB_DT_INTERFACE) {
            if ((d[5] == 0xe0 && d[6] == 1 && d[7] == 3) ||
                (d[5] == 0xef && d[6] == 4 && d[7] == 1) ||
                (d[5] == 0x02 && d[6] == 2 && d[7] == 0xff)) {
                f->ifnum = d[2];
                f->config = config;
                section = 1;
            } else if (f->ifnum >= 0 && d[5] == USB_CLASS_DATA && d[3] == 0
                       && d[2] == f->ifnum + 1) {
                section = 2;
            } else {
                section = 0;
            }
        } else if (d[1] == USB_DT_ENDPOINT) {
            UsbEndpointDescriptor *ep = (UsbEndpointDescriptor *)d; /* all u8 */
            int type = ep->bmAttributes & USB_ENDPOINT_XFERTYPE_MASK;

            if (section == 1 && type == USB_ENDPOINT_XFER_INT)
                f->intr = ep;
            else if (section == 2 && type == USB_ENDPOINT_XFER_BULK) {
                if (ep->bEndpointAddress & USB_DIR_IN)
                    f->in = ep;
                else
                    f->out = ep;
            }
        }
    }
    return f->in != NULL && f->out != NULL;
}

static struct found g_found; /* saved by probe() for attach() */

static int probe(int devId)
{
    struct found f;
    int match;

    step = 0xB0; /* probe called */
    match = dev.id < 0 && find_rndis(devId, &f);
    if (match) {
        g_found = f;
        step = 0xB1; /* RNDIS device matched */
    }
    return match;
}

/* Bump session and wake any blocked waiters. */
static void kick(void)
{
    session++;
    set_event(wake_ev, EV_KICK);
    set_event(ctl.ev, EV_KICK);
    set_event(txctl.ev, EV_KICK);
    set_event(rx_ev, EV_KICK);
    set_event(tx_ev, EV_KICK);
}

static int attach(int devId)
{
    struct found f = g_found;

    step = 0xB2; /* attach called */
    if (dev.id >= 0) { step = 0xB3; return -1; }
    if (f.in == NULL || f.out == NULL) {
        if (!find_rndis(devId, &f)) { step = 0xB4; return -1; }
        g_found = f;
    }
    dev.config = f.config;
    dev.ifnum = f.ifnum;
    dev.in_addr = f.in->bEndpointAddress;
    dev.out_addr = f.out->bEndpointAddress;
    dev.maxpkt_out = (f.out->wMaxPacketSizeLB | (f.out->wMaxPacketSizeHB << 8)) & 0x7ff;
    dev.maxpkt_intr = 8;
    if (f.intr != NULL) {
        int m = (f.intr->wMaxPacketSizeLB | (f.intr->wMaxPacketSizeHB << 8)) & 0x7ff;
        if (m > 0 && m <= (int)sizeof(intr_buf))
            dev.maxpkt_intr = m;
    }
    dev.ctrl = sceUsbdOpenPipe(devId, NULL);
    /* PS2 usbhdfsd pattern: IN uses OpenPipe, OUT uses OpenPipeAligned. */
    dev.in = sceUsbdOpenPipe(devId, f.in);
    dev.out = sceUsbdOpenPipeAligned(devId, f.out);
    dev.intr = f.intr != NULL ? sceUsbdOpenPipe(devId, f.intr) : -1;
    if (dev.ctrl < 0 || dev.in < 0 || dev.out < 0 || dev.maxpkt_out == 0) {
        state = RNDIS_ERR_CONFIG;
        step = 0xB5;
        usb_err = dev.ctrl < 0 ? dev.ctrl : (dev.in < 0 ? dev.in : dev.out);
        return -1;
    }
    dev.id = devId;
    state = RNDIS_STARTING;
    step = 0xB6; /* attached, waking device thread */
    kick();
    return 0;
}

/* usbd closes pipes itself; pending transfers may never complete. */
static int detach(int devId)
{
    if (devId == dev.id) {
        dev.id = -1;
        link_up = 0;
        state = RNDIS_NO_DEVICE;
        memset(&g_found, 0, sizeof(g_found));
        kick();
    }
    return 0;
}

static sceUsbdLddOps ops = { NULL, NULL, "usbrndis", probe, attach, detach };

static int if_init(void) { return 0; }
static void if_deinit(void) {}

/* Called from the SIF interrupt handler. */
static void if_xmit(void)
{
    set_event(xmit_ev, EV_XMIT);
}

static int if_ioctl(unsigned int cmd, void *args, unsigned int args_len, void *out, unsigned int len)
{
    (void)args; (void)args_len;
    switch (cmd) {
        case USBRNDIS_IOCTL_STATS: {
            struct usbrndis_stats st;

            if (len < sizeof(st))
                return -1;
            st.state = state;
            st.step = step;
            st.status = last_status;
            st.usb_err = usb_err;
            st.last_rtype = last_rtype;
            st.last_len = last_len;
            st.tx_err = tx_err;
            st.notifications = n_notify;
            st.rx_frames = n_rx;
            st.tx_ok = n_tx;
            st.tx_errors = n_txerr;
            memcpy(out, &st, sizeof(st));
            return 0;
        }
        case USBRNDIS_IOCTL_STATE:
            return state;
        case USBRNDIS_IOCTL_STEP:
            return step;
        case USBRNDIS_IOCTL_STATUS:
            return last_status;
        case USBRNDIS_IOCTL_USBERR:
            return usb_err;
        case USBRNDIS_IOCTL_LAST_RTYPE:
            return link_up ? tx_err : last_rtype; /* once linked, "rsp" shows the last TX error */
        case USBRNDIS_IOCTL_LAST_LEN:
            return link_up ? n_notify : last_len; /* once linked, "len" shows notify count */
        case USBRNDIS_IOCTL_RX_FRAMES:
            return n_rx;
        case USBRNDIS_IOCTL_TX_OK:
            return n_tx;
        case USBRNDIS_IOCTL_TX_ERR:
            return n_txerr;
        case NETMAN_NETIF_IOCTL_ETH_GET_MAC:
            if (len < sizeof(mac))
                return -1;
            memcpy(out, mac, sizeof(mac));
            return 0;
        case NETMAN_NETIF_IOCTL_GET_LINK_STATUS:
            return link_up ? NETMAN_NETIF_ETH_LINK_STATE_UP : NETMAN_NETIF_ETH_LINK_STATE_DOWN;
        case NETMAN_NETIF_IOCTL_ETH_GET_LINK_MODE:
            return NETMAN_NETIF_ETH_LINK_MODE_10M_FDX; /* nominal: full-speed USB */
        default:
            return -1;
    }
}

static struct NetManNetIF netif = {
    "URN",
    NETMAN_NETIF_ETHERNET,
    0,
    if_init,
    if_deinit,
    if_xmit,
    if_ioctl,
    0
};

static int start_thread(void (*entry)(void *))
{
    iop_thread_t t = {0};
    int id;

    t.attr = TH_C;
    t.thread = entry;
    t.stacksize = 0x1000;
    t.priority = 42;
    id = CreateThread(&t);
    return id < 0 ? id : StartThread(id, NULL);
}

static int new_event(void)
{
    iop_event_t ev = {0};

    ev.attr = 2; /* EA_MULTI */
    return CreateEventFlag(&ev);
}

static void delete_events(void)
{
    const int ev[] = { ctl.ev, txctl.ev, rx_ev, tx_ev, wake_ev, xmit_ev };
    int i;

    for (i = 0; i < (int)(sizeof(ev) / sizeof(ev[0])); i++)
        if (ev[i] >= 0)
            DeleteEventFlag(ev[i]);
}

int _start(int argc, char *argv[])
{
    (void)argc; (void)argv;

    step = 0xA0;
    ctl.ev = new_event();
    txctl.ev = new_event();
    rx_ev = new_event();
    tx_ev = new_event();
    wake_ev = new_event();
    xmit_ev = new_event();
    if (ctl.ev < 0 || txctl.ev < 0 || rx_ev < 0 || tx_ev < 0 || wake_ev < 0 || xmit_ev < 0) {
        delete_events();
        return MODULE_NO_RESIDENT_END;
    }
    if ((netif_id = NetManRegisterNetIF(&netif)) < 0) {
        step = 0xAE;
        delete_events();
        return MODULE_NO_RESIDENT_END;
    }
    step = 0xA1;
    /* Past this point NETMAN holds pointers into us, so stay resident. */
    if (start_thread(device_thread) < 0 || start_thread(tx_thread) < 0) {
        step = 0xAF;
        printf("usbrndis: startup failed\n");
    } else if (sceUsbdRegisterLdd(&ops) != 0) {
        step = 0xAD;
        printf("usbrndis: sceUsbdRegisterLdd failed\n");
    } else {
        step = 0xA2; /* ready, waiting for device */
    }
    return MODULE_RESIDENT_END;
}