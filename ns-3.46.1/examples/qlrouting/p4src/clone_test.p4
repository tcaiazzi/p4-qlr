/* -*- P4_16 -*- */
/*
 * Test program for the ingress-to-egress clone of the ns-3 P4 pipeline.
 *
 * Packets are forwarded with static rules (same table and actions that
 * generate_p4_commands.py fills when QLR is not active). Every IPv4 packet
 * received from another switch is also cloned back to its ingress port. In
 * egress the clone is rewritten and truncated to Ethernet + IPv4, so that it
 * can be told apart in the traces:
 *   - ipv4.protocol       = CLONE_PROTO, dropped by the switch that receives it;
 *   - ipv4.identification = the tag preserved across the clone;
 *   - ipv4.total_len      = 20.
 */
#include <core.p4>
#include <v1model.p4>

const bit<16> ETHERTYPE_IPV4 = 0x0800;
const bit<8> CLONE_PROTO = 253;
const bit<8> CLONE_TAG = 0xAB;
const bit<9> HOST_PORT = 1;
const bit<32> CLONE_LEN = 34; /* Ethernet (14) + IPv4 (20) */

header ethernet_h {
    bit<48> dst_addr;
    bit<48> src_addr;
    bit<16> ether_type;
}

header ipv4_h {
    bit<4>  version;
    bit<4>  ihl;
    bit<6>  dscp;
    bit<2>  ecn;
    bit<16> total_len;
    bit<16> identification;
    bit<3>  flags;
    bit<13> frag_offset;
    bit<8>  ttl;
    bit<8>  protocol;
    bit<16> hdr_checksum;
    bit<32> src_addr;
    bit<32> dst_addr;
}

struct metadata {
    @field_list(1)
    bit<8> clone_tag;
    /* Never set: the forwarding table has the key only to accept the rules
     * written for qlr.p4, which match any destination port here */
    bit<16> l4_dst_port;
}

struct headers {
    ethernet_h ethernet;
    ipv4_h ipv4;
}

parser PktParser(packet_in packet,
                 out headers hdr,
                 inout metadata meta,
                 inout standard_metadata_t standard_metadata) {
    state start {
        packet.extract(hdr.ethernet);
        transition select(hdr.ethernet.ether_type) {
            ETHERTYPE_IPV4: parse_ipv4;
            default: accept;
        }
    }

    state parse_ipv4 {
        packet.extract(hdr.ipv4);
        transition accept;
    }
}

control PktVerifyChecksum(inout headers hdr, inout metadata meta) {
    apply {
    }
}

control IngressPipe(inout headers hdr,
                    inout metadata meta,
                    inout standard_metadata_t standard_metadata) {
    action drop() {
        mark_to_drop(standard_metadata);
    }

    action set_nhop(bit<9> port) {
        standard_metadata.egress_spec = port;
        hdr.ipv4.ttl = hdr.ipv4.ttl - 1;
    }

    table classify {
        key = {
            hdr.ipv4.dst_addr: lpm;
            hdr.ipv4.protocol: exact;
            meta.l4_dst_port: ternary;
        }
        actions = {
            set_nhop;
            drop;
        }
        size = 1024;
        default_action = drop;
    }

    apply {
        /* Clones stop at the switch that receives them */
        if (!hdr.ipv4.isValid() || hdr.ipv4.protocol == CLONE_PROTO) {
            drop();
            return;
        }

        classify.apply();

        if (standard_metadata.ingress_port != HOST_PORT) {
            meta.clone_tag = CLONE_TAG;
            /* Mirror session p is bound to port p by the simulator */
            clone_preserving_field_list(CloneType.I2E,
                                        (bit<32>) standard_metadata.ingress_port,
                                        1);
        }
    }
}

control EgressPipe(inout headers hdr,
                   inout metadata meta,
                   inout standard_metadata_t standard_metadata) {
    apply {
        /* instance_type 1 is an ingress-to-egress clone */
        if (standard_metadata.instance_type == 1) {
            hdr.ipv4.protocol = CLONE_PROTO;
            hdr.ipv4.identification = (bit<16>) meta.clone_tag;
            hdr.ipv4.total_len = 20;
            truncate(CLONE_LEN);
        }
    }
}

control PktComputeChecksum(inout headers hdr, inout metadata meta) {
    apply {
        update_checksum(
            hdr.ipv4.isValid(),
            {
                hdr.ipv4.version,
                hdr.ipv4.ihl,
                hdr.ipv4.dscp,
                hdr.ipv4.ecn,
                hdr.ipv4.total_len,
                hdr.ipv4.identification,
                hdr.ipv4.flags,
                hdr.ipv4.frag_offset,
                hdr.ipv4.ttl,
                hdr.ipv4.protocol,
                hdr.ipv4.src_addr,
                hdr.ipv4.dst_addr
            },
            hdr.ipv4.hdr_checksum,
            HashAlgorithm.csum16
        );
    }
}

control PktDeparser(packet_out packet, in headers hdr) {
    apply {
        packet.emit(hdr);
    }
}

V1Switch(
    PktParser(),
    PktVerifyChecksum(),
    IngressPipe(),
    EgressPipe(),
    PktComputeChecksum(),
    PktDeparser()
) main;
