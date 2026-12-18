/* -*- P4_16 -*- */
#include <core.p4>
#include <v1model.p4>

#include "include/defines.p4"
#include "include/headers.p4"
#include "include/parser.p4"
#include "include/checksums.p4"

/*
 * The Q-table is stored by columns: register q_col_<j> holds, for every
 * destination identifier, the Q-value of the neighbor reached through port
 * j + 1. The code below is the same for any number of destinations: only the
 * number of columns (N_COLS) is fixed, and each column is one macro call.
 */
#define Q_REGISTER(j) register<bit<8>>(MAX_DST) q_col_##j

/* One step of the row minimum. Columns outside the DAG mask do not take part */
#define Q_MIN(j)                                                          \
    q_col_##j.read(q_value, (bit<32>) dst_id);                            \
    if (col_mask[j:j] == 1 && (!min_found || q_value < min_value)) {      \
        min_value = q_value;                                              \
        min_index = j;                                                    \
        min_found = true;                                                 \
    }

#define Q_READ(j)                                                         \
    if (in_col == j) {                                                    \
        q_col_##j.read(q_old, (bit<32>) hdr.qlr.dst);                     \
    }

#define Q_WRITE(j)                                                        \
    if (in_col == j) {                                                    \
        q_col_##j.write((bit<32>) hdr.qlr.dst, q_new);                    \
    }

control IngressPipe(inout headers hdr,
                    inout metadata meta,
                    inout standard_metadata_t standard_metadata) {
    Q_REGISTER(0);
    Q_REGISTER(1);
    Q_REGISTER(2);
    Q_REGISTER(3);
    Q_REGISTER(4);
    Q_REGISTER(5);
    Q_REGISTER(6);
    Q_REGISTER(7);

    /* Congestion level of the egress queue of each port, written by the simulator */
    register<bit<8>>(N_COLS) ig_qdepths;
    /* This switch's topology node id (for logs) */
    register<bit<8>>(1) node_id_reg;
    /*
     * When the last feedback about a destination left from a port, in
     * nanoseconds. Index: column of the port * MAX_DST + destination.
     */
    register<bit<48>>(N_COLS * MAX_DST) fb_last_ts;
    /*
     * Column the last data packet toward each destination left from, plus
     * one (0: no packet yet). Only read to count the changes of next hop.
     */
    register<bit<8>>(MAX_DST) last_col;

    /*
     * QLR messages per port: probes and feedbacks sent and received, probes
     * not sent because a recent feedback covers the pair, feedbacks not sent
     * because the previous one is too recent or the port takes none, feedbacks
     * sent on a port whose queue is above the first level, messages discarded.
     * cnt_path_change counts, on the new port, the data packets that leave
     * from a different port than the previous one toward the same destination.
     */
    counter(N_COLS, CounterType.packets) cnt_probe_tx;
    counter(N_COLS, CounterType.packets) cnt_probe_rx;
    counter(N_COLS, CounterType.packets) cnt_probe_suppressed;
    counter(N_COLS, CounterType.packets) cnt_fb_tx;
    counter(N_COLS, CounterType.packets) cnt_fb_rx;
    counter(N_COLS, CounterType.packets) cnt_fb_suppressed;
    counter(N_COLS, CounterType.packets) cnt_fb_tx_cong;
    counter(N_COLS, CounterType.packets) cnt_qlr_drop;
    counter(N_COLS, CounterType.packets) cnt_path_change;

    action drop() {
        mark_to_drop(standard_metadata);
    }

    /* Run-time configuration, set as the default action of qlr_config */
    bit<1> cfg_probe_en = 0;
    bit<1> cfg_fb_en = 0;
    bit<1> cfg_cov_en = 0;
    bit<1> cfg_use_remote = 0;
    bit<8> cfg_alpha_shift = 0;
    bit<48> cfg_t_fb = 0;
    bit<48> cfg_t_probe = 0;
    action set_config(bit<1> probe_en,
                      bit<1> fb_en,
                      bit<1> cov_en,
                      bit<1> use_remote,
                      bit<8> alpha_shift,
                      bit<48> t_fb,
                      bit<48> t_probe) {
        cfg_probe_en = probe_en;         /* answer triggers with probes */
        cfg_fb_en = fb_en;               /* send feedbacks on protected packets */
        cfg_cov_en = cov_en;             /* no probe for a pair a recent feedback covers */
        cfg_use_remote = use_remote;     /* add the advertised cost to the local one */
        cfg_alpha_shift = alpha_shift;   /* learning rate alpha = 2^-alpha_shift */
        cfg_t_fb = t_fb;                 /* minimum time between two feedbacks, in ns */
        cfg_t_probe = t_probe;           /* how long a feedback covers its pair, in ns */
    }

    table qlr_config {
        actions = {
            set_config;
        }
        default_action = set_config(1, 0, 0, 1, 0, 0, 0);
    }

    /* Protected packets get a destination identifier, the others a static next hop */
    bit<8> dst_id = 0;
    action qlr_dst(bit<8> d) {
        dst_id = d;
    }

    action set_nhop(bit<9> port) {
        standard_metadata.egress_spec = port;
        hdr.ipv4.ttl = hdr.ipv4.ttl - 1;
    }

    table classify {
        key = {
            hdr.ipv4.dst_addr: lpm;
            hdr.ipv4.protocol: exact;
            meta.l4_lookup.dst_port: ternary;
        }
        actions = {
            qlr_dst;
            set_nhop;
            drop;
        }
        size = 1024;
        default_action = drop;
    }

    /*
     * Columns that the DAG of a destination admits at this switch. The switch
     * the destination is attached to has no column to choose from: it delivers
     * on the local port and its residual cost is 0.
     */
    bit<8> col_mask = 0;
    bool dst_local = false;
    bit<9> local_port = 0;
    action set_mask(bit<8> mask) {
        col_mask = mask;
    }

    action set_local(bit<9> port) {
        dst_local = true;
        local_port = port;
    }

    table dst_mask {
        key = {
            dst_id: exact;
        }
        actions = {
            set_mask;
            set_local;
            NoAction;
        }
        size = MAX_DST;
        default_action = NoAction;
    }

    /* Local cost of a port for a destination, given the congestion level of its queue */
    bit<8> level = 0;
    bit<8> weight = 0;
    action set_weight(bit<8> w) {
        weight = w;
    }

    table weights {
        key = {
            level: exact;
            hdr.qlr.dst: exact;
        }
        actions = {
            set_weight;
        }
        size = 1024;
    }

    /*
     * Pairs (neighbor, destination) this switch advertises: the neighbor is
     * addressed by the subnet of its host, and can reach the destination
     * through this switch.
     */
    action send_probe(bit<9> port) {
        standard_metadata.egress_spec = port;
    }

    table probe_pairs {
        key = {
            hdr.ipv4.dst_addr: lpm;
            hdr.qlr.dst: exact;
        }
        actions = {
            send_probe;
        }
        size = 2048;
    }

    /*
     * Ports that face another switch: a protected packet received there is
     * answered with a feedback, cloned through the mirror session of the port.
     */
    bit<32> fb_session = 0;
    action enable_fb(bit<32> session) {
        fb_session = session;
    }

    table fb_enable {
        key = {
            standard_metadata.ingress_port: exact;
        }
        actions = {
            enable_fb;
        }
        size = N_COLS;
    }

    /*
     * What the port a feedback leaves from allows, given the congestion level
     * of its queue: a longer time between two feedbacks of a pair, or no
     * feedback at all. Without an entry the time is t_fb.
     */
    bit<8> fb_level = 0;
    bit<48> fb_period = 0;
    bool fb_blocked = false;
    action set_fb_period(bit<48> period) {
        fb_period = period;
    }

    action block_fb() {
        fb_blocked = true;
    }

    table fb_limits {
        key = {
            standard_metadata.ingress_port: exact;
            fb_level: exact;
        }
        actions = {
            set_fb_period;
            block_fb;
            NoAction;
        }
        size = N_COLS * N_LEVELS;
        default_action = NoAction;
    }

    apply {
        bit<8> node_id;
        node_id_reg.read(node_id, 0);

        qlr_config.apply();

        bool is_data = false;
        bool is_trigger = false;
        /* Column of the neighbor behind the ingress port */
        bit<8> in_col = (bit<8>) (standard_metadata.ingress_port - 1);

        if (hdr.qlr.isValid()) {
            if (hdr.qlr.type == QLR_TRIGGER) {
                bool covered = false;
                if (cfg_probe_en == 1) {
                    if (probe_pairs.apply().hit) {
                        dst_id = hdr.qlr.dst;
                        /*
                         * The neighbor already has a fresh cost for this
                         * destination if a feedback went to it less than
                         * t_probe ago (0: no feedback sent yet).
                         */
                        if (cfg_cov_en == 1) {
                            bit<32> out_col = (bit<32>) standard_metadata.egress_spec - 1;
                            bit<48> last_fb;
                            fb_last_ts.read(last_fb, out_col * MAX_DST + (bit<32>) dst_id);
                            if (last_fb != 0 &&
                                standard_metadata.ingress_global_timestamp - last_fb < cfg_t_probe) {
                                covered = true;
                                cnt_probe_suppressed.count(out_col);
                            }
                        }
                        is_trigger = !covered;
                    }
                }
                if (!is_trigger) {
                    if (!covered) {
                        cnt_qlr_drop.count((bit<32>) in_col);
                    }
                    drop();
                }
            } else {
                /*
                 * The neighbor on column in_col advertises its residual cost:
                 * the new sample for that column is the local cost of the
                 * port plus the advertised cost.
                 */
                ig_qdepths.read(level, (bit<32>) in_col);
                if (weights.apply().hit) {
                    bit<8> sample = weight;
                    if (cfg_use_remote == 1) {
                        sample = weight |+| hdr.qlr.value;
                    }

                    bit<8> q_old = 0;
                    Q_READ(0)
                    Q_READ(1)
                    Q_READ(2)
                    Q_READ(3)
                    Q_READ(4)
                    Q_READ(5)
                    Q_READ(6)
                    Q_READ(7)

                    /* Q <- Q + alpha * (sample - Q), moving by at least 1 when they differ */
                    bit<8> q_new = sample;
                    if (cfg_alpha_shift != 0) {
                        bit<8> step = 0;
                        if (sample > q_old) {
                            step = (sample - q_old) >> cfg_alpha_shift;
                            if (step == 0) {
                                step = 1;
                            }
                            q_new = q_old + step;
                        } else if (sample < q_old) {
                            step = (q_old - sample) >> cfg_alpha_shift;
                            if (step == 0) {
                                step = 1;
                            }
                            q_new = q_old - step;
                        }
                    }

                    Q_WRITE(0)
                    Q_WRITE(1)
                    Q_WRITE(2)
                    Q_WRITE(3)
                    Q_WRITE(4)
                    Q_WRITE(5)
                    Q_WRITE(6)
                    Q_WRITE(7)

                    if (hdr.qlr.type == QLR_FEEDBACK) {
                        cnt_fb_rx.count((bit<32>) in_col);
                    } else {
                        cnt_probe_rx.count((bit<32>) in_col);
                    }
                    log_msg("node {} update dst {} col {}: level {} weight {} value {} q {} -> {}",
                            {node_id, hdr.qlr.dst, in_col, level, weight, hdr.qlr.value, q_old, q_new});
                } else {
                    cnt_qlr_drop.count((bit<32>) in_col);
                }
                /* QLR messages never travel more than one hop */
                drop();
            }
        } else if (hdr.ipv4.isValid()) {
            switch (classify.apply().action_run) {
                qlr_dst: {
                    is_data = true;
                }
            }
        } else {
            drop();
        }

        if (is_data || is_trigger) {
            /* Residual cost toward dst_id and the column that gives it */
            bit<8> q_value = 0;
            bit<8> min_value = 0;
            bit<8> min_index = 0;
            bool min_found = false;

            dst_mask.apply();
            if (dst_local) {
                min_found = true;
            } else {
                Q_MIN(0)
                Q_MIN(1)
                Q_MIN(2)
                Q_MIN(3)
                Q_MIN(4)
                Q_MIN(5)
                Q_MIN(6)
                Q_MIN(7)
            }

            if (!min_found) {
                /* No admitted column: this switch has no route for the destination */
                if (is_trigger) {
                    cnt_qlr_drop.count((bit<32>) in_col);
                }
                drop();
            } else if (is_data) {
                if (dst_local) {
                    standard_metadata.egress_spec = local_port;
                } else {
                    standard_metadata.egress_spec = (bit<9>) min_index + 1;

                    /* Measurement only: changes of next hop toward dst_id */
                    bit<8> prev_col;
                    last_col.read(prev_col, (bit<32>) dst_id);
                    if (prev_col != min_index + 1) {
                        if (prev_col != 0) {
                            cnt_path_change.count((bit<32>) min_index);
                        }
                        last_col.write((bit<32>) dst_id, min_index + 1);
                    }
                }
                hdr.ipv4.ttl = hdr.ipv4.ttl - 1;
                log_msg("node {} forward dst {} col {} cost {} -> egress {}",
                        {node_id, dst_id, min_index, min_value, standard_metadata.egress_spec});

                /*
                 * Tell the upstream switch the residual cost from here, at
                 * most once every t_fb per destination, or less often if
                 * the queue the feedback would join is congested.
                 */
                if (cfg_fb_en == 1) {
                    if (fb_enable.apply().hit) {
                        ig_qdepths.read(fb_level, (bit<32>) in_col);
                        fb_period = cfg_t_fb;
                        fb_limits.apply();

                        bit<32> ts_index = (bit<32>) in_col * MAX_DST + (bit<32>) dst_id;
                        bit<48> now = standard_metadata.ingress_global_timestamp;
                        bit<48> last;
                        fb_last_ts.read(last, ts_index);
                        if (!fb_blocked && now - last >= fb_period) {
                            fb_last_ts.write(ts_index, now);
                            meta.fb_dst = dst_id;
                            meta.fb_value = min_value;
                            clone_preserving_field_list(CloneType.I2E, fb_session, FB_FIELD_LIST);
                            cnt_fb_tx.count((bit<32>) in_col);
                            if (fb_level > 1) {
                                cnt_fb_tx_cong.count((bit<32>) in_col);
                            }
                            log_msg("node {} feedback dst {} cost {} -> egress {}",
                                    {node_id, dst_id, min_value, standard_metadata.ingress_port});
                        } else {
                            cnt_fb_suppressed.count((bit<32>) in_col);
                        }
                    }
                }
            } else {
                /* The trigger becomes the probe, toward the port set by probe_pairs */
                hdr.qlr.type = QLR_PROBE;
                hdr.qlr.value = min_value;
                hdr.udp.checksum = 0;
                cnt_probe_tx.count((bit<32>) (standard_metadata.egress_spec - 1));
                log_msg("node {} probe dst {} cost {} -> egress {}",
                        {node_id, dst_id, min_value, standard_metadata.egress_spec});
            }
        }
    }
}

control EgressPipe(inout headers hdr,
                   inout metadata meta,
                   inout standard_metadata_t standard_metadata) {
    apply {
        /*
         * The clone of a protected packet becomes the feedback: the transport
         * header is replaced by UDP and the QLR header, the payload is cut.
         */
        if (standard_metadata.instance_type == PKT_INSTANCE_TYPE_INGRESS_CLONE) {
            hdr.tcp.setInvalid();
            hdr.tcp_options.setInvalid();

            hdr.qlr.setValid();
            hdr.qlr.type = QLR_FEEDBACK;
            hdr.qlr.dst = meta.fb_dst;
            hdr.qlr.value = meta.fb_value;

            hdr.udp.setValid();
            hdr.udp.src_port = QLR_UDP_PORT;
            hdr.udp.dst_port = QLR_UDP_PORT;
            hdr.udp.len = FB_UDP_LEN;
            hdr.udp.checksum = 0;

            /* It travels backward: addressed to the source of the packet */
            ipv4_addr_t src_addr = hdr.ipv4.src_addr;
            hdr.ipv4.src_addr = hdr.ipv4.dst_addr;
            hdr.ipv4.dst_addr = src_addr;
            hdr.ipv4.protocol = PROTO_UDP;
            hdr.ipv4.total_len = FB_IPV4_LEN;
            hdr.ipv4.ttl = 1;

            truncate(FB_FRAME_LEN);
        }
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
