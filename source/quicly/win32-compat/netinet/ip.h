/* NNBuild addition, not part of upstream: see ../sys/socket.h. */
#include "../sys/socket.h"

/* The ECN bits of the IP type-of-service byte, as <netinet/ip.h> names them. */
#ifndef IPTOS_ECN_MASK
#define IPTOS_ECN_NOT_ECT 0x00
#define IPTOS_ECN_ECT1 0x01
#define IPTOS_ECN_ECT0 0x02
#define IPTOS_ECN_CE 0x03
#define IPTOS_ECN_MASK 0x03
#endif
