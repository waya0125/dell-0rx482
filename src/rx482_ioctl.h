#ifndef RX482_IOCTL_H
#define RX482_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct rx482_comres_req {
    __u8  unit_id;
    __u8  pad;
    __u16 selector;
    __u32 command;
    __u16 len;
    __u16 out_len;
    __u8  data[264];
};

#define RX482_IOC_COMRES  _IOWR('R', 1, struct rx482_comres_req)
#define RX482_IOC_START   _IO('R', 2)
#define RX482_IOC_STOP    _IO('R', 3)

#endif /* RX482_IOCTL_H */
