#ifndef QLR_UTILS_H
#define QLR_UTILS_H

#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/p4-switch-module.h"

#include <map>
#include <random>

using namespace ns3;

extern std::map<uint32_t, uint64_t> queueBufferSlice;

void computeQueueBufferSlice(Ptr<P4SwitchNetDevice> p4Device);

void updateQdepth(Ptr<P4SwitchNetDevice> p4Device,
                  std::string colorUpdateInterval = "200ns",
                  bool hysteresisEnabled = true);

/**
 * Set the thresholds between the congestion levels of a queue as queueing
 * delays, e.g. "5ms,20ms,80ms". With an empty string the thresholds stay at
 * one, two and three quarters of the queue limit.
 */
void setQueueThresholds(std::string thresholds);

/**
 * Write, for every switch port, how many times the congestion level of its
 * queue changed and the time spent at each level.
 */
void dumpQueueLevelStats(NodeContainer switches,
                         const std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
                         std::string fileName);

void traceQdepthUpdate(Ptr<P4SwitchNetDevice> p4Device, Ptr<OutputStreamWrapper> qdepthFile);

void traceQdepth(Ptr<P4SwitchNetDevice> p4Device, std::string fileName);

void traceDrops(Ptr<P4SwitchNetDevice> p4Device, std::string fileName);

void startTcpFlow(Ptr<Node> receiverHost,
                  uint16_t addressIndex,
                  Ptr<Node> senderHost,
                  uint16_t port,
                  float startTime,
                  float endTime,
                  std::string rate,
                  uint32_t flowDataSize,
                  uint32_t packetSize,
                  std::string resultsPath,
                  std::string congestionControl = "TcpLinuxReno");

void startUdpFlow(Ptr<Node> receiverHost,
                  uint16_t addressIndex,
                  Ptr<Node> senderHost,
                  uint16_t port,
                  std::string rate,
                  uint32_t packetSize,
                  float start_time,
                  float end_time,
                  float burstDataSize);

std::pair<NodeContainer, NodeContainer> createTopology(
    const std::vector<std::pair<int, int>> edges,
    std::vector<int> hostsVector,
    uint16_t numNodes,
    std::string switchBandwidth,
    std::string hostBandwidth,
    bool dumpTraffic,
    std::string resultsPath,
    std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
    std::string mode,
    std::string colorUpdateInterval,
    std::string p4programPath,
    std::string p4baseCommandPath,
    bool hysteresisEnabled = true);

NodeContainer addHosts(NodeContainer switches,
                       const std::vector<int> hostsVector,
                       std::string hostBandwidth,
                       bool dumpTraffic,
                       std::string resultsPath);

void generateWorkloadFromFile(NodeContainer hosts,
                              std::vector<int> hostsVector,
                              std::string workloadFilePath,
                              std::string congestionControl,
                              std::string resultsPath,
                              std::string mode);

/**
 * Emulate the packet generator of the switches with the hosts attached to them.
 *
 * The triggers file lists the pairs (node, neighbor, destination id) for which a node
 * advertises its residual cost. For each pair the host of the node sends, every period,
 * a QLR trigger addressed to the host of the neighbor: the switch of the node turns it
 * into a probe for that neighbor. All the triggers of a node leave together, with a
 * random phase per node.
 */
void installProbeTriggers(NodeContainer hosts, std::string triggersFilePath, Time period);

/**
 * Write the QLR counters of every switch port to a file, one line per counter:
 * switch, port, counter name, packets.
 */
void dumpQlrCounters(NodeContainer switches,
                     const std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
                     std::string fileName);

Ptr<P4SwitchNetDevice> configureP4Switch(Ptr<Node> switchNode,
                                         std::string commandsPath,
                                         P4SwitchHelper switchHelper,
                                         std::string colorUpdateInterval,
                                         std::string mode,
                                         bool hysteresisEnabled = true);

class QLRDeparser : public P4PacketDeparser
{
  public:
    static TypeId GetTypeId();
    Ptr<Packet> get_ns3_packet(std::unique_ptr<bm::Packet> bm_packet) override;
};

struct TopologyResult
{
    ns3::NodeContainer switches;
    std::map<uint32_t, ns3::NetDeviceContainer> switchInterfaces;
};

#endif