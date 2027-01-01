#define DUMP_RPC_ID 0x52440001
#define REPORT_SIZE 1536

/* usbrndis.irx state, read through NetManIoctl() (the result is the return value). */
#define USBRNDIS_IOCTL_STATE 0x7000
enum usbrndis_state {
    RNDIS_NO_DEVICE = 0,
    RNDIS_STARTING,
    RNDIS_ERR_CONFIG, /* SET_CONFIGURATION or opening the pipes */
    RNDIS_ERR_INIT,   /* REMOTE_NDIS_INITIALIZE_MSG */
    RNDIS_ERR_MAC,    /* query of OID_802_3_PERMANENT_ADDRESS */
    RNDIS_ERR_FILTER, /* set of OID_GEN_CURRENT_PACKET_FILTER */
    RNDIS_UP,
    RNDIS_ERR_RX      /* bulk IN keeps failing */
};

#define USBRNDIS_IOCTL_STEP      0x7001
#define USBRNDIS_IOCTL_STATUS    0x7002
#define USBRNDIS_IOCTL_USBERR    0x7003
#define USBRNDIS_IOCTL_RX_FRAMES 0x7004
#define USBRNDIS_IOCTL_TX_OK     0x7005
#define USBRNDIS_IOCTL_TX_ERR    0x7006
#define USBRNDIS_IOCTL_LAST_RTYPE 0x7007
#define USBRNDIS_IOCTL_LAST_LEN   0x7008

/* Everything above in one call. Must fit NetMan's 64-byte ioctl output. */
#define USBRNDIS_IOCTL_STATS      0x7009
struct usbrndis_stats {
    int state, step, status, usb_err, last_rtype, last_len;
    int tx_err, notifications, rx_frames, tx_ok, tx_errors;
};

/* step low byte within a command (high byte is the RNDIS message type) */
#define STEP_SEND_FAIL 0x01
#define STEP_SENT      0x02
#define STEP_REPLY_OK  0x03
#define STEP_REPLY_ERR 0x04
#define STEP_TIMEOUT   0x05