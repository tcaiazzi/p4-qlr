/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2018 Stanford University
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation;
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 * Author: Stephen Ibanez <sibanez@stanford.edu>
 * Author: Mariano Scazzariello <marianos@kth.se>
 */

#ifndef P4_PIPELINE_H
#define P4_PIPELINE_H

#define MAX_PKT_SIZE 9000
#define DEFAULT_DROP_PORT 511

#include <ns3/packet.h>
#include <ns3/pointer.h>
#include <ns3/simulator.h>

#include <bm/bm_sim/packet.h>
#include <bm/bm_sim/simple_pre_lag.h>
#include <bm/bm_sim/switch.h>
#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>

namespace ns3
{
/**
 * \ingroup p4-switch
 *
 * A P4 programmable pipeline.
 * This is inspired from ns3-bmv2, with added support for egress processing and multicasting.
 */
class P4Pipeline : public bm::Switch
{
  public:
    /**
     * \brief P4Pipeline constructor
     */
    P4Pipeline(std::string jsonFile, std::string name);

    /**
     * \brief Run the provided CLI commands to populate table entries
     */
    std::string run_cli_commands(std::string commands);

    /**
     * \brief Unused
     */
    int receive_(port_t port_num, const char* buffer, int len) override;

    /**
     * \brief Unused
     */
    void start_and_return_() override;

    /**
     * \brief Invoke the P4 processing ingress pipeline (parser, match-action)
     */
    std::unique_ptr<bm::Packet> process_ingress(Ptr<const Packet> ns3_packet,
                                                uint32_t ingress_port);

    void process_tm(
        std::list<std::tuple<uint16_t, uint16_t, std::unique_ptr<bm::Packet>>>* pkts_to_egress,
        std::unique_ptr<bm::Packet> packet);

    /**
     * \brief Invoke the P4 processing egress pipeline (match-action, deparser)
     */
    int process_egress(std::unique_ptr<bm::Packet>& packet,
                       int pkt_len,
                       uint16_t egress_port,
                       uint32_t qid,
                       uint64_t enq_qdepth,
                       uint64_t deq_qdepth,
                       int64_t enq_tstamp);

    /**
     * \brief Run only the deparser on a packet, restoring it to wire format without running the egress match-action pipeline.
     */
    void deparse(std::unique_ptr<bm::Packet>& packet);

    /**
     * \brief Bind a mirror session to an egress port.
     *
     * The simple_switch Thrift service is not exposed by this pipeline, so sessions cannot be
     * installed with mirroring_add from the CLI: they are configured from C++.
     */
    void add_mirror_session(uint16_t session_id, uint16_t egress_port);

    /**
     * \brief Whether the packet is an ingress-to-egress clone.
     */
    static bool is_ingress_clone(bm::Packet* packet);

  private:
    enum PktInstanceType
    {
        PKT_INSTANCE_TYPE_NORMAL,
        PKT_INSTANCE_TYPE_INGRESS_CLONE,
        PKT_INSTANCE_TYPE_EGRESS_CLONE,
        PKT_INSTANCE_TYPE_COALESCED,
        PKT_INSTANCE_TYPE_RECIRC,
        PKT_INSTANCE_TYPE_REPLICATION,
        PKT_INSTANCE_TYPE_RESUBMIT,
    };

    /**
     * \brief Process the multicasting of a packet
     */
    void process_multicast(
        std::list<std::tuple<uint16_t, uint16_t, std::unique_ptr<bm::Packet>>>* pkts_to_egress,
        bm::Packet* packet,
        unsigned int mgid);

    /**
     * \brief Convert the NS3 packet ptr into a bmv2 pkt ptr
     */
    std::unique_ptr<bm::Packet> get_bm_packet(Ptr<const Packet> ns3_packet, uint32_t ingress_port);

    /**
     * \brief Create the ingress-to-egress clone requested by the ingress pipeline, if any.
     *
     * Mirrors what bmv2 simple_switch does in its ingress thread: the copy is the packet as it
     * entered the switch, parsed again, carrying only the metadata of the requested field list.
     * The copy is kept in m_i2e_clone until process_tm hands it to the egress.
     */
    void process_ingress_clone(bm::Packet* packet,
                               const bm::Packet::buffer_state_t& packet_in_state,
                               uint32_t ingress_port,
                               int ingress_len);

  private:
    const uint32_t drop_port = DEFAULT_DROP_PORT;

    static std::atomic<int> thrift_port;
    static std::atomic<bm::packet_id_t> packet_id;
    static std::mutex init_mutex;

    uint8_t ns2bm_buf[MAX_PKT_SIZE];
    std::shared_ptr<bm::McSimplePreLAG> pre;

    std::unordered_map<uint16_t, uint16_t> m_mirror_sessions; //!< session id -> egress port
    std::unique_ptr<bm::Packet> m_i2e_clone; //!< clone waiting for process_tm
    uint16_t m_i2e_clone_port{0};            //!< egress port of the waiting clone
};

} // namespace ns3

#endif /* P4_PIPELINE_H */
