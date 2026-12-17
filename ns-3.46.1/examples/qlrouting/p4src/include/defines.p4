#ifndef __DEFINES__
#define __DEFINES__

typedef bit<48>  mac_addr_t;
typedef bit<32> ipv4_addr_t;

const bit<16> ETHERTYPE_IPV4 = 0x0800;

const bit<8> PROTO_TCP = 6;
const bit<8> PROTO_UDP = 17;
const bit<8> PROTO_SRV6 = 43;
const bit<8> PROTO_IPV6 = 41;

/* QLR messages are UDP datagrams sent to this port */
const bit<16> QLR_UDP_PORT = 33333;

/* QLR message types */
const bit<8> QLR_TRIGGER = 0;   /* from the packet generator: asks for a probe */
const bit<8> QLR_PROBE = 1;     /* residual cost sent on a trigger */
const bit<8> QLR_FEEDBACK = 2;  /* residual cost sent back on a data packet */

/* Q-table size: one column per port, one entry per destination identifier */
#define N_COLS 8
#define MAX_DST 256
/* Congestion levels of an egress queue */
#define N_LEVELS 4

/* Metadata preserved in the clone that becomes a feedback */
#define FB_FIELD_LIST 1
/* v1model instance_type of an ingress-to-egress clone */
#define PKT_INSTANCE_TYPE_INGRESS_CLONE 1
/* A feedback on the wire: Ethernet (14) + IPv4 (20) + UDP (8) + QLR (3) */
const bit<16> FB_IPV4_LEN = 31;
const bit<16> FB_UDP_LEN = 11;
const bit<32> FB_FRAME_LEN = 45;

/* Struct to store L4 ports */
struct l4_lookup_t {
    bit<16> src_port;
    bit<16> dst_port;
}

#endif
