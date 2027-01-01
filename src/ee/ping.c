/*
 * Network test through the phone, with usbrndis.irx as the NETMAN interface
 * under lwIP: wait for DHCP, ping the phone and 8.8.8.8, then try TCP connects.
 */
#include <kernel.h>
#include <netman.h>
#include <ps2ip.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <timer.h>
#include <debug.h>
#include <string.h>
#include <unistd.h>
#include "../common.h"

#define LWIP_DONTWAIT 0x08 /* ps2ip hands flags straight to lwIP */

/*
 * The TCP test calls lwIP directly. libcglue's socket() returns an fdman
 * descriptor, while lwip_ioctl/lwip_select expect an lwIP socket index, and
 * mixing them causes EBADF (9). libps2ip exports the lwip_* symbols.
 */
#undef lwip_socket
#undef lwip_close
#undef lwip_connect
#undef lwip_select
#undef lwip_ioctl
#undef lwip_setsockopt
#undef lwip_getsockopt
extern int lwip_socket(int domain, int type, int protocol);
extern int lwip_close(int s);
extern int lwip_connect(int s, const struct sockaddr *name, socklen_t namelen);
extern int lwip_select(int maxfdp1, fd_set *readset, fd_set *writeset, fd_set *exceptset, struct timeval *timeout);
extern int lwip_ioctl(int s, long cmd, void *argp);
extern int lwip_getsockopt(int s, int level, int optname, void *optval, socklen_t *optlen);

static struct in_addr dhcp_gw; /* the phone, as given by DHCP */

static int link_is_up(void)
{
    return NetManIoctl(NETMAN_NETIF_IOCTL_GET_LINK_STATUS, NULL, 0, NULL, 0)
        == NETMAN_NETIF_ETH_LINK_STATE_UP;
}

static void print_ip(const struct in_addr *a)
{
    const unsigned char *p = (const unsigned char *)&a->s_addr;

    scr_printf("%d.%d.%d.%d", p[0], p[1], p[2], p[3]);
}

/* Waits for link and a DHCP lease (about 20 s). Returns 1 when bound. */
static int net_up(void)
{
    static int stack_ready;
    t_ip_info info;
    int i;

    scr_printf("Waiting for USB tethering and DHCP...\n");
    for (i = 0; i < 20; i++, sleep(1)) {
        if (!link_is_up()) {
            scr_printf("  rndis state %d step %x status %x usb %d\n",
                       NetManIoctl(USBRNDIS_IOCTL_STATE, NULL, 0, NULL, 0),
                       NetManIoctl(USBRNDIS_IOCTL_STEP, NULL, 0, NULL, 0),
                       NetManIoctl(USBRNDIS_IOCTL_STATUS, NULL, 0, NULL, 0),
                       NetManIoctl(USBRNDIS_IOCTL_USBERR, NULL, 0, NULL, 0));
            continue;
        }
        if (!stack_ready) {
            /* Only now: lwIP reads the MAC once, during ps2ipInit. */
            struct ip4_addr ip = {0}, nm = {0}, gw = {0};
            ps2ipInit(&ip, &nm, &gw);
            stack_ready = 1;
        }
        if (ps2ip_getconfig("sm0", &info) <= 0)
            continue;
        if (!info.dhcp_enabled) {
            info.dhcp_enabled = 1;
            ps2ip_setconfig(&info);
        } else if (info.dhcp_status == DHCP_STATE_BOUND) {
            scr_printf("PS2 address: ");
            print_ip(&info.ipaddr);
            scr_printf("\n");
            dhcp_gw = info.gw; /* network byte order */
            return 1;
        }
    }
    scr_printf("Timed out. Is USB tethering on?\n");
    return 0;
}

/* Milliseconds elapsed since a GetTimerSystemTime() value. */
static int ms_since(u64 start)
{
    return (int)((GetTimerSystemTime() - start) / (kBUSCLK / 1000));
}

/* Internet checksum. len must be even. */
static unsigned short checksum(const unsigned char *p, int len)
{
    unsigned int sum = 0;
    int i;
    for (i = 0; i < len; i += 2)
        sum += (p[i] << 8) | p[i + 1];
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return ~sum;
}

/* Sends one ICMP echo request and waits up to 5 s for its reply.
 * Returns the round trip in ms, or -1 on timeout or send error. */
static int icmp_ping(int s, const struct sockaddr_in *to)
{
    static unsigned short seq;
    unsigned char out[40] = {8, 0, 0, 0, 0x52, 0x44}, in[128];
    unsigned short sum;
    u64 start;

    seq++;
    out[6] = seq >> 8;
    out[7] = seq;
    sum = checksum(out, sizeof(out));
    out[2] = sum >> 8;
    out[3] = sum;

    start = GetTimerSystemTime();
    if (sendto(s, out, sizeof(out), 0, (const struct sockaddr *)to, sizeof(*to)) < 0)
        return -1;

    while (ms_since(start) < 5000) {
        int n = recvfrom(s, in, sizeof(in), LWIP_DONTWAIT, NULL, NULL);
        int ihl = n > 0 ? (in[0] & 15) * 4 : 0; /* reply includes IP header */
        if (n >= ihl + 8 && ihl >= 20 && in[ihl] == 0
            && memcmp(in + 12, &to->sin_addr, 4) == 0
            && memcmp(in + ihl + 4, out + 4, 4) == 0)
            return ms_since(start);
        usleep(1000);
    }
    return -1;
}

/* Pings one address four times and prints the results. */
static void ping_host(int s, const char *label, const struct in_addr *addr)
{
    struct sockaddr_in to;
    int i, ms;

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr = *addr;

    scr_printf("ping %s ", label);
    print_ip(addr);
    scr_printf("\n");
    for (i = 0; i < 4; i++, sleep(1)) {
        ms = icmp_ping(s, &to);
        if (ms < 0)
            scr_printf("  no reply\n");
        else
            scr_printf("  reply %d ms\n", ms);
    }
}

/* TCP connect with a 3 s limit. Returns the time in ms, or -1 with *err set. */
static int tcp_connect_test(const struct in_addr *addr, unsigned short port, int *err)
{
    struct sockaddr_in to;
    struct timeval tv;
    fd_set wset;
    socklen_t len;
    unsigned long nonblock = 1;
    int s, n, rc, soerr = 0, ms = -1;
    u64 start;

    *err = 0;
    if ((s = lwip_socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        *err = errno;
        return -1;
    }
    if (lwip_ioctl(s, FIONBIO, &nonblock) < 0) {
        *err = errno;
        scr_printf("  ioctl(FIONBIO) failed: %d\n", *err);
        lwip_close(s);
        return -1;
    }

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr = *addr;
    to.sin_port = htons(port);

    start = GetTimerSystemTime();
    rc = lwip_connect(s, (struct sockaddr *)&to, sizeof(to));
    if (rc == 0) {
        lwip_close(s);
        return ms_since(start);
    }
    /* Nonblocking connect: wait. Never hardcode errno: newlib's EINPROGRESS is 119, not Linux's 115. */
    if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
        *err = errno;
        lwip_close(s);
        return -1;
    }

    FD_ZERO(&wset);
    FD_SET(s, &wset);
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    n = lwip_select(s + 1, NULL, &wset, NULL, &tv);

    if (n > 0) {
        len = sizeof(soerr);
        if (lwip_getsockopt(s, SOL_SOCKET, SO_ERROR, (void *)&soerr, &len) < 0)
            *err = errno;
        else
            *err = soerr;
        if (*err == 0)
            ms = ms_since(start);
    } else if (n == 0) {
        *err = ETIMEDOUT;
    } else {
        *err = errno;
    }
    lwip_close(s);
    return ms;
}

/* Tries the phone's DNS port, then public hosts until one connects. */
static void tcp_check(void)
{
    static const struct {
        unsigned int ip; /* host byte order */
        unsigned short port;
        const char *label;
    } targets[] = {
        {0x08080808, 53,  "8.8.8.8:53 (TCP DNS port)"},
        {0x01010101, 80,  "1.1.1.1:80"},
        {0x01010101, 443, "1.1.1.1:443"},
    };
    struct in_addr addr;
    int i, ms, err, any = 0;

    scr_printf("TCP connect test:\n");

    if (dhcp_gw.s_addr != 0) {
        ms = tcp_connect_test(&dhcp_gw, 53, &err); /* Android tethering runs DNS on the phone */
        scr_printf("phone gateway ");
        print_ip(&dhcp_gw);
        scr_printf(":53 ");
        if (ms >= 0)
            scr_printf("connected %d ms\n", ms);
        else
            scr_printf("no reply (err %d)\n", err);
    }

    for (i = 0; i < (int)(sizeof(targets) / sizeof(targets[0])); i++) {
        addr.s_addr = htonl(targets[i].ip);
        ms = tcp_connect_test(&addr, targets[i].port, &err);
        scr_printf("%s ", targets[i].label);
        if (ms >= 0) {
            scr_printf("connected %d ms\n", ms);
            any = 1;
            break;
        }
        scr_printf("failed/timeout (err %d)\n", err);
    }
    if (!any)
        scr_printf("No TCP target reachable; check the phone's mobile uplink/firewall.\n");
}

/* Entry point for the X button. Despite the name, it tests fixed IP addresses. */
void ping_google(void)
{
    struct in_addr google;
    int s;

    if (!net_up())
        return;

    google.s_addr = htonl(0x08080808);

    s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s >= 0) {
        /* Gateway first: separates "PS2 <-> phone" from "phone <-> internet". */
        if (dhcp_gw.s_addr != 0)
            ping_host(s, "phone", &dhcp_gw);
        ping_host(s, "internet", &google);
        close(s);
    } else {
        scr_printf("No raw sockets (err %d).\n", errno);
    }
    tcp_check();
}
