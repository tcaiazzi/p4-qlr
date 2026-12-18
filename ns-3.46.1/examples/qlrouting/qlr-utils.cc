#include "qlr-utils.h"

#include "socket-utils.h"
#include "tracer.h"
#include "utils.h"
#include "workload_parser.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/p4-switch-module.h"
#include "ns3/point-to-point-module.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("qlr-utils");

std::map<uint32_t, uint64_t> queueBufferSlice;
std::map<Ptr<Node>, uint32_t> hostToIndexMap;

// Format of QLR messages, as defined in p4src/include/defines.p4
static const uint16_t QLR_UDP_PORT = 33333;
static const uint8_t QLR_TRIGGER = 0;

void
computeQueueBufferSlice(Ptr<P4SwitchNetDevice> p4Device)
{
    queueBufferSlice[p4Device->GetNode()->GetId()] =
        p4Device->m_mmu->DynamicThreshold(0, 0, "egress");
}

ns3::Time
ParseTimeString(const std::string& timeStr)
{
    size_t pos = 0;
    while (pos < timeStr.length() && std::isdigit(timeStr[pos]))
        pos++;

    double value = std::stod(timeStr.substr(0, pos));
    std::string unit = timeStr.substr(pos);

    if (unit == "ms")
        return ns3::MilliSeconds(value);
    if (unit == "us")
        return ns3::MicroSeconds(value);
    if (unit == "ns")
        return ns3::NanoSeconds(value);
    if (unit == "s")
        return ns3::Seconds(value);

    return ns3::MilliSeconds(value);
}

// Thresholds between the congestion levels as queueing delays. Empty: the
// levels are the quarters of the queue limit
static std::vector<Time> queueThresholds;

// Congestion levels of the queues of a switch, by port index
struct QueueLevelStats
{
    std::vector<uint64_t> changes;                       // changes of level
    std::vector<std::array<int64_t, 5>> timeNs;          // time at each level
    std::vector<int64_t> sinceNs;                        // when the current level began
    std::vector<std::array<uint64_t, 3>> thresholdBytes; // delay thresholds in bytes
};

// By node id. The entries are created with the switches, each one is then
// touched only by the events of its node
static std::map<uint32_t, QueueLevelStats> queueLevelStats;

void
setQueueThresholds(std::string thresholds)
{
    queueThresholds.clear();
    std::stringstream stream(thresholds);
    std::string item;
    while (std::getline(stream, item, ','))
    {
        queueThresholds.push_back(ParseTimeString(item));
    }
    if (queueThresholds.empty())
    {
        return;
    }
    if (queueThresholds.size() != 3 || queueThresholds[0] <= Seconds(0) ||
        queueThresholds[0] >= queueThresholds[1] || queueThresholds[1] >= queueThresholds[2])
    {
        NS_FATAL_ERROR("Invalid queue thresholds '" << thresholds
                                                    << "': expected three increasing delays");
    }
}

static void
initQueueLevelStats(Ptr<P4SwitchNetDevice> p4Device)
{
    Ptr<Node> node = p4Device->GetNode();
    QueueLevelStats& stats = queueLevelStats[node->GetId()];
    uint32_t nPorts = p4Device->GetNPorts();
    stats.changes.assign(nPorts, 0);
    stats.timeNs.assign(nPorts, {0, 0, 0, 0, 0});
    stats.sinceNs.assign(nPorts, 0);
    stats.thresholdBytes.assign(nPorts, {0, 0, 0});

    for (uint32_t p = 0; p < nPorts && !queueThresholds.empty(); p++)
    {
        // The ports of the switch are the devices of the node, in the same order
        DataRateValue rate;
        node->GetDevice(p)->GetAttribute("DataRate", rate);
        for (size_t i = 0; i < queueThresholds.size(); i++)
        {
            stats.thresholdBytes[p][i] = static_cast<uint64_t>(
                rate.Get().GetBitRate() / 8.0 * queueThresholds[i].GetSeconds());
        }
    }
}

// Level of a queue with the thresholds given as delays: the one its occupancy
// falls in, whatever the previous level was. With the hysteresis a threshold
// is crossed 10% above it going up and 10% below it going down
static uint64_t
delayQueueLevel(const std::array<uint64_t, 3>& thresholds,
                uint64_t egressBytes,
                uint64_t prevColor,
                bool hysteresisEnabled)
{
    uint64_t level = (prevColor >= 1 && prevColor <= 4) ? prevColor : 1;
    while (level < 4)
    {
        uint64_t t = thresholds[level - 1];
        if (egressBytes <= t + (hysteresisEnabled ? t / 10 : 0))
        {
            break;
        }
        level++;
    }
    while (level > 1)
    {
        uint64_t t = thresholds[level - 2];
        if (egressBytes >= t - (hysteresisEnabled ? t / 10 : 0))
        {
            break;
        }
        level--;
    }
    return level;
}

void
dumpQueueLevelStats(NodeContainer switches,
                    const std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
                    std::string fileName)
{
    std::ofstream out(fileName);
    out << "# switch port level_changes s_level1 s_level2 s_level3 s_level4 "
           "threshold_bytes_2 threshold_bytes_3 threshold_bytes_4"
        << std::endl;

    int64_t now = Simulator::Now().GetNanoSeconds();
    for (uint32_t i = 0; i < switches.GetN(); i++)
    {
        auto it = p4SwitchMap.find(switches.Get(i));
        if (it == p4SwitchMap.end() || it->second->m_p4_pipeline == nullptr)
        {
            continue;
        }
        Ptr<P4SwitchNetDevice> p4Device = it->second;
        auto statsIt = queueLevelStats.find(p4Device->GetNode()->GetId());
        if (statsIt == queueLevelStats.end())
        {
            continue;
        }
        const QueueLevelStats& stats = statsIt->second;
        uint64_t colorSlice = queueBufferSlice.at(p4Device->GetNode()->GetId()) / 4;

        for (uint32_t p = 1; p < p4Device->GetNPorts(); p++)
        {
            std::array<int64_t, 5> timeNs = stats.timeNs[p];
            uint64_t level = p4Device->m_mmu->colorEgress[p][0];
            if (level >= 1 && level <= 4)
            {
                timeNs[level] += now - stats.sinceNs[p];
            }
            out << p4Device->GetName() << " " << p + 1 << " " << stats.changes[p];
            for (uint32_t l = 1; l <= 4; l++)
            {
                out << " " << timeNs[l] / 1e9;
            }
            for (uint32_t t = 0; t < 3; t++)
            {
                out << " "
                    << (queueThresholds.empty() ? colorSlice * (t + 1)
                                                : stats.thresholdBytes[p][t]);
            }
            out << std::endl;
        }
    }
}

void
updateQdepth(Ptr<P4SwitchNetDevice> p4Device, std::string colorUpdateInterval, bool hysteresisEnabled)
{
    uint64_t totalBufferSlice = queueBufferSlice.at(p4Device->GetNode()->GetId());

    uint64_t colorSlice = totalBufferSlice / 4;

    P4Pipeline* pline = p4Device->m_p4_pipeline;

    if (pline != nullptr)
    {
        std::string nodeName = p4Device->GetName();

        for (size_t p = 1; p < p4Device->GetNPorts(); ++p)
        {
            uint64_t egressBytes = p4Device->m_mmu->GetEgressBytes(p, 0);

            uint64_t prevColor = p4Device->m_mmu->colorEgress[p][0];

            uint64_t newColor = prevColor;

            uint64_t t1 = colorSlice;
            uint64_t t2 = colorSlice * 2;
            uint64_t t3 = colorSlice * 3;
            uint64_t t4 = colorSlice * 4;

            uint64_t hysteresis = hysteresisEnabled ? (colorSlice / 10) : 0;

            if (!queueThresholds.empty())
            {
                newColor = delayQueueLevel(
                    queueLevelStats.at(p4Device->GetNode()->GetId()).thresholdBytes[p],
                    egressBytes,
                    prevColor,
                    hysteresisEnabled);
            }
            else if (prevColor == 1)
            {
                if (egressBytes > (t1 + hysteresis))
                {
                    newColor = 2;
                }
            }
            else if (prevColor == 2)
            {
                if (egressBytes > (t2 + hysteresis))
                {
                    newColor = 3;
                }
                else if (egressBytes < (t1 - hysteresis))
                {
                    newColor = 1;
                }
            }
            else if (prevColor == 3)
            {
                if (egressBytes > (t3 + hysteresis))
                {
                    newColor = 4;
                }
                else if (egressBytes < (t2 - hysteresis))
                {
                    newColor = 2;
                }
            }
            else if (prevColor == 4)
            {
                if (egressBytes < (t3 - hysteresis))
                {
                    newColor = 3;
                }
            }
            else
            {
                newColor = 1;
            }

            if (newColor != prevColor)
            {
                NS_LOG_INFO("Node: " << nodeName << " Port: " << p + 1
                                     << " Egress Bytes: " << egressBytes << " Color: " << newColor);

                p4Device->m_mmu->colorEgress[p][0] = newColor;

                QueueLevelStats& stats = queueLevelStats.at(p4Device->GetNode()->GetId());
                int64_t now = Simulator::Now().GetNanoSeconds();
                if (prevColor >= 1 && prevColor <= 4)
                {
                    stats.timeNs[p][prevColor] += now - stats.sinceNs[p];
                    stats.changes[p]++;
                }
                stats.sinceNs[p] = now;
            }

            pline->register_write(0, "IngressPipe.ig_qdepths", p, bm::Data(newColor));
        }
    }

    Simulator::Schedule(ParseTimeString(colorUpdateInterval),
                        &updateQdepth,
                        p4Device,
                        colorUpdateInterval,
                        hysteresisEnabled);
}

void
traceQdepthUpdate(Ptr<P4SwitchNetDevice> p4Device, Ptr<OutputStreamWrapper> qdepthFile)
{
    uint64_t totalBufferSlice = queueBufferSlice.at(p4Device->GetNode()->GetId());
    uint64_t colorSlice = (uint64_t)(totalBufferSlice / 4.0f);

    P4Pipeline* pline = p4Device->m_p4_pipeline;
    if (pline != nullptr)
    {
        std::string nodeName = p4Device->GetName();
        for (size_t p = 1; p < p4Device->GetNPorts(); ++p)
        {
            uint64_t egressBytes = p4Device->m_mmu->GetEgressBytes(p, 0);
            *qdepthFile->GetStream()
                << Simulator::Now().GetSeconds() << " " << p + 1 << " " << egressBytes << std::endl;
            *qdepthFile->GetStream() << std::flush;
        }
    }

    Simulator::Schedule(Seconds(0.1), &traceQdepthUpdate, p4Device, qdepthFile);
}

void
traceQdepth(Ptr<P4SwitchNetDevice> p4Device, std::string fileName)
{
    AsciiTraceHelper ascii;
    Ptr<OutputStreamWrapper> qdepthFile = ascii.CreateFileStream(fileName);

    Simulator::ScheduleWithContext(p4Device->GetNode()->GetId(),
                                   NanoSeconds(200),
                                   &traceQdepthUpdate,
                                   p4Device,
                                   qdepthFile);
}

static Ptr<OutputStreamWrapper> dropsFile;
static std::mutex dropsFileMutex;

static std::string
GetFlowString(Ptr<Packet> p)
{
    Ptr<Packet> pCopy = p->Copy();

    EthernetHeader ethHdr;
    pCopy->RemoveHeader(ethHdr);

    Ipv4Header ipHdr;
    pCopy->RemoveHeader(ipHdr);

    uint8_t proto = ipHdr.GetProtocol();

    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << ipHdr.GetSource().Get() << "|"
        << std::setw(8) << ipHdr.GetDestination().Get() << std::dec << "|"
        << static_cast<uint32_t>(proto);

    if (proto == 0x06) // TCP
    {
        TcpHeader tcpHdr;
        pCopy->RemoveHeader(tcpHdr);
        oss << "|" << tcpHdr.GetSourcePort() << "|" << tcpHdr.GetDestinationPort();
    }
    else if (proto == 0x11) // UDP
    {
        UdpHeader udpHdr;
        pCopy->RemoveHeader(udpHdr);
        oss << "|" << udpHdr.GetSourcePort() << "|" << udpHdr.GetDestinationPort();
    }

    return oss.str();
}

static void
traceIngressDrop(uint32_t nodeId,
                 uint32_t port,
                 uint32_t qIndex,
                 uint64_t bytes,
                 uint64_t threshold,
                 Ptr<Packet> p)
{
    std::string flow = GetFlowString(p);
    std::lock_guard<std::mutex> lock(dropsFileMutex);
    *dropsFile->GetStream() << Simulator::Now().GetSeconds() << " INGRESS " << nodeId << " "
                           << port << " " << qIndex << " " << bytes << " " << threshold << " "
                           << p->GetSize() << " " << flow << std::endl;
    *dropsFile->GetStream() << std::flush;
}

static void
traceEgressDrop(uint32_t nodeId,
                uint32_t port,
                uint32_t qIndex,
                uint64_t bytes,
                uint64_t threshold,
                Ptr<Packet> p)
{
    std::string flow = GetFlowString(p);
    std::lock_guard<std::mutex> lock(dropsFileMutex);
    *dropsFile->GetStream() << Simulator::Now().GetSeconds() << " EGRESS " << nodeId << " "
                           << port << " " << qIndex << " " << bytes << " " << threshold << " "
                           << p->GetSize() << " " << flow << std::endl;
    *dropsFile->GetStream() << std::flush;
}

void
traceDrops(Ptr<P4SwitchNetDevice> p4Device, std::string fileName)
{
    if (!dropsFile)
    {
        AsciiTraceHelper ascii;
        dropsFile = ascii.CreateFileStream(fileName);
    }

    p4Device->m_mmu->TraceConnectWithoutContext("IngressDropTrace",
                                                MakeCallback(&traceIngressDrop));
    p4Device->m_mmu->TraceConnectWithoutContext("EgressDropTrace",
                                                MakeCallback(&traceEgressDrop));
}

TypeId
QLRDeparser::GetTypeId()
{
    static TypeId tid = TypeId("QLRDeparser")
                            .SetParent<P4PacketDeparser>()
                            .AddConstructor<QLRDeparser>();
    return tid;
}

Ptr<Packet>
QLRDeparser::get_ns3_packet(std::unique_ptr<bm::Packet> bm_packet)
{
    uint8_t* bm_buf = (uint8_t*)bm_packet.get()->data();
    size_t len = bm_packet.get()->get_data_size();

    Buffer b;
    b.AddAtStart(len);
    b.Begin().Write(bm_buf, len);

    Buffer::Iterator it = b.Begin();
    EthernetHeader eth;
    eth.Deserialize(it);
    it.Next(eth.GetSerializedSize());
    size_t offset = eth.GetSerializedSize();

    uint16_t ether_type = eth.GetLengthType();

    Ipv4Header ipv4;
    TcpHeader tcp;
    UdpHeader udp;
    uint8_t next_hdr = 0;
    if (ether_type == 0x0800)
    {
        ipv4.Deserialize(it);
        it.Next(ipv4.GetSerializedSize());
        offset += ipv4.GetSerializedSize();

        next_hdr = ipv4.GetProtocol();
    }

    if (next_hdr == 6)
    {
        tcp.Deserialize(it);
        it.Next(tcp.GetSerializedSize());
        offset += tcp.GetSerializedSize();
    }
    else if (next_hdr == 17)
    {
        udp.Deserialize(it);
        it.Next(udp.GetSerializedSize());
        offset += udp.GetSerializedSize();
    }

    Ptr<Packet> p = Create<Packet>(bm_buf + offset, len - offset);
    /* Headers are added in reverse order */
    if (next_hdr == 6)
    {
        p->AddHeader(tcp);
    }
    else if (next_hdr == 17)
        p->AddHeader(udp);

    if (ether_type == 0x0800)
        p->AddHeader(ipv4);

    p->AddHeader(eth);

    return p;
}

Ptr<P4SwitchNetDevice>
configureP4Switch(Ptr<Node> switchNode,
                  std::string commandsPath,
                  P4SwitchHelper switchHelper,
                  std::string colorUpdateInterval,
                  std::string mode,
                  bool hysteresisEnabled)
{
    if (!commandsPath.empty())
    {
        NS_LOG_INFO("Configuring P4 Switch " << Names::FindName(switchNode)
                                             << " with commands from " << commandsPath);
        switchHelper.SetDeviceAttribute("PipelineCommands",
                                        StringValue(loadCommands(commandsPath)));
    }

    NetDeviceContainer p4DevContainer = switchHelper.Install(switchNode, getAllDevices(switchNode));
    Ptr<P4SwitchNetDevice> p4Switch = DynamicCast<P4SwitchNetDevice>(p4DevContainer.Get(0));
    p4Switch->m_mmu->SetAlphaIngress(1.0 / 8);
    p4Switch->m_mmu->SetBufferPool(64 * 1024 * 1024);
    p4Switch->m_mmu->SetIngressPool(64 * 1024 * 1024);
    p4Switch->m_mmu->SetAlphaEgress(1.0 / 8);
    p4Switch->m_mmu->SetEgressPool(64 * 1024 * 1024);
    p4Switch->m_mmu->node_id = p4Switch->GetNode()->GetId();
    computeQueueBufferSlice(p4Switch);
    initQueueLevelStats(p4Switch);

    if (mode == "qlr")
    {
        NS_LOG_INFO("Scheduling Qdepth updates for " << Names::FindName(switchNode) << " every "
                                                     << colorUpdateInterval);
        Simulator::ScheduleWithContext(switchNode->GetId(),
                                       MicroSeconds(0),
                                       &updateQdepth,
                                       p4Switch,
                                       colorUpdateInterval,
                                       hysteresisEnabled);
    }

    return p4Switch;
}

std::pair<NodeContainer, NodeContainer>
createTopology(const std::vector<std::pair<int, int>> edges,
               std::vector<int> hostsVector,
               uint16_t numNodes,
               std::string switchBandwidth,
               std::string hostBandwidth,
               bool dumpTraffic,
               std::string resultsPath,
               std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
               std::string colorUpdateInterval,
               std::string mode,
               std::string p4programPath,
               std::string p4baseCommandPath,
               bool hysteresisEnabled)
{
    NS_LOG_INFO("Creating topology with parameters:");
    NS_LOG_INFO("Number of nodes: " << numNodes);
    NS_LOG_INFO("Switch bandwidth: " << switchBandwidth);
    NS_LOG_INFO("Host bandwidth: " << hostBandwidth);
    NS_LOG_INFO("Dump traffic: " << (dumpTraffic ? "true" : "false"));
    NS_LOG_INFO("Results path: " << resultsPath);

    // Log edges
    std::ostringstream edgesStr;
    edgesStr << "Edges: ";
    for (const auto& edge : edges)
    {
        edgesStr << "(" << edge.first << "," << edge.second << ") ";
    }
    NS_LOG_INFO(edgesStr.str());

    // Log hosts vector
    std::ostringstream hostsStr;
    hostsStr << "Hosts vector: ";
    for (int host : hostsVector)
    {
        hostsStr << host << " ";
    }
    NS_LOG_INFO(hostsStr.str());

    NodeContainer switches;
    switches.Create(numNodes);

    std::map<uint32_t, NetDeviceContainer> switchInterfaces = {};

    for (uint32_t i = 0; i < numNodes; i++)
    {
        std::string switchName = "s" + std::to_string(i + 1);
        Names::Add(switchName, switches.Get(i));
    }

    NodeContainer hosts = addHosts(switches, hostsVector, hostBandwidth, dumpTraffic, resultsPath);

    PointToPointHelper p2p;
    p2p.SetDeviceAttribute("DataRate", StringValue(switchBandwidth));
    p2p.SetDeviceAttribute("Mtu", UintegerValue(1500));
    p2p.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));

    for (const auto& edge : edges)
    {
        NetDeviceContainer link =
            p2p.Install(NodeContainer(switches.Get(edge.first), switches.Get(edge.second)));
        switchInterfaces[edge.first].Add(link.Get(0));
        switchInterfaces[edge.second].Add(link.Get(1));
    }

    P4SwitchHelper qlrHelper;
    qlrHelper.SetDeviceAttribute("PipelineJson", StringValue(p4programPath));
    qlrHelper.SetDeviceAttribute("PacketDeparser", PointerValue(CreateObject<QLRDeparser>()));

    for (uint32_t i = 0; i < numNodes; i++)
    {
        std::string commandsPath = "";
        if (!p4baseCommandPath.empty())
        {
            // p4baseCommandPath is the full commands directory (topology-named);
            // just append the per-switch file.
            commandsPath = p4baseCommandPath + "/s" + std::to_string(i + 1) + ".txt";
        }
        Ptr<Node> switchNode = switches.Get(i);

        Ptr<P4SwitchNetDevice> p4Switch = configureP4Switch(switchNode,
                                                            commandsPath,
                                                            qlrHelper,
                                                            colorUpdateInterval,
                                                            mode,
                                                            hysteresisEnabled);

        p4SwitchMap[switchNode] = p4Switch;

        traceQdepth(p4Switch,
                    getPath(resultsPath, "qdepth/" + Names::FindName(switchNode) + ".txt"));

        traceDrops(p4Switch, getPath(resultsPath, "drops.txt"));
    }

    if (dumpTraffic)
    {
        std::string tracesPath = getPath(resultsPath, "traces/dump");
        std::filesystem::create_directories(tracesPath);
        p2p.EnablePcapAll(tracesPath, true);
    }

    return {switches, hosts};
}

std::map<Ptr<Node>, uint32_t> nodeToNextTcpSocketIndex;

void
startTcpFlow(Ptr<Node> receiverHost,
             uint16_t addressIndex,
             Ptr<Node> senderHost,
             uint16_t port,
             float startTime,
             float endTime,
             std::string rate,
             uint32_t flowDataSize,
             uint32_t packetSize,
             std::string resultsPath,
             std::string congestionControl)
{
    Ptr<Ipv4> receiverHostIpv4 = receiverHost->GetObject<Ipv4>();

    ApplicationContainer hostSenderApp;

    if (rate == "0")
    {
        hostSenderApp =
            createTcpApplication(receiverHostIpv4->GetAddress(1, addressIndex).GetAddress(),
                                 port,
                                 senderHost,
                                 flowDataSize,
                                 congestionControl);
    }
    else
    {
        hostSenderApp =
            createOnOffTcpApplication(receiverHostIpv4->GetAddress(1, addressIndex).GetAddress(),
                                      port,
                                      senderHost,
                                      rate,
                                      packetSize,
                                      flowDataSize,
                                      congestionControl);
    }

    hostSenderApp.Start(Seconds(startTime));

    if (endTime > 0)
        hostSenderApp.Stop(Seconds(endTime));

    if (nodeToNextTcpSocketIndex.find(senderHost) == nodeToNextTcpSocketIndex.end())
    {
        nodeToNextTcpSocketIndex[senderHost] = 1;
    }
    uint32_t socketIndex = nodeToNextTcpSocketIndex[senderHost];
    nodeToNextTcpSocketIndex[senderHost] = socketIndex + 1;

    std::string fileName = Names::FindName(senderHost) + "-" + Names::FindName(receiverHost) + "-" +
                           std::to_string(port);

    std::string retransmissionPath =
        getPath(getPath(resultsPath, "retransmissions"), fileName + ".rtx");
    NS_LOG_INFO("Starting TCP Retransmission tracking for " + Names::FindName(senderHost) + " -> " +
                Names::FindName(receiverHost) + " on port " + std::to_string(port) +
                " with socket index " + std::to_string(socketIndex) + " saving to " +
                retransmissionPath);

    Simulator::Schedule(Seconds(startTime + 0.2),
                        &startTcpRtx,
                        senderHost,
                        retransmissionPath,
                        socketIndex);

    std::string cwndPath = getPath(getPath(resultsPath, "cwnd"), fileName + ".cwnd");

    NS_LOG_INFO("Starting CWND tracking for " + Names::FindName(senderHost) + " -> " +
                Names::FindName(receiverHost) + " on port " + std::to_string(port) +
                " with socket index " + std::to_string(socketIndex) + " saving to " + cwndPath);
    ;
    Simulator::Schedule(Seconds(startTime + 0.2),
                        &TraceCwnd,
                        cwndPath,
                        senderHost->GetId(),
                        socketIndex);
}

void
startUdpFlow(Ptr<Node> receiverHost,
             uint16_t addressIndex,
             Ptr<Node> senderHost,
             uint16_t port,
             std::string rate,
             uint32_t packetSize,
             float start_time,
             float end_time,
             float burstDataSize)
{
    Ptr<Ipv4> receiverHostIpv4 = receiverHost->GetObject<Ipv4>();

    Ipv4Address dst_addr = receiverHostIpv4->GetAddress(1, addressIndex).GetAddress();

    NS_LOG_INFO("Starting UDP flow from " << Names::FindName(senderHost) << " to " << dst_addr
                                          << " on port " << std::to_string(port) << " rate " << rate
                                          << " start " << std::to_string(start_time) << " end "
                                          << std::to_string(end_time) << " dataSize "
                                          << burstDataSize);

    ApplicationContainer hostSenderApp =
        createUdpApplication(dst_addr, port, senderHost, rate, packetSize, burstDataSize);
    hostSenderApp.Start(Seconds(start_time));
    if (end_time > 0)
        hostSenderApp.Stop(Seconds(end_time));
}

NodeContainer
addHosts(NodeContainer switches,
         const std::vector<int> hostsVector,
         std::string hostBandwidth,
         bool dumpTraffic,
         std::string resultsPath)
{
    NodeContainer hosts;

    std::map<uint32_t, NetDeviceContainer> hostInterfaces = {};

    PointToPointHelper p2p_host;
    p2p_host.SetDeviceAttribute("DataRate", StringValue(hostBandwidth));
    p2p_host.SetDeviceAttribute("Mtu", UintegerValue(1500));
    p2p_host.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));

    for (uint32_t i = 0; i < hostsVector.size(); i++)
    {
        NS_LOG_DEBUG("Creating host h" << i + 1 << " and connecting to switch s" << i + 1);
        Ptr<Node> host = CreateObject<Node>();
        hostToIndexMap[host] = i;
        Names::Add("host" + std::to_string(i + 1), host);

        Ptr<Node> switchNode = switches.Get(i);

        NetDeviceContainer link = p2p_host.Install(NodeContainer(host, switchNode));
        hostInterfaces[i].Add(link.Get(0));
        // switchInterfaces[i].Add(link.Get(1));
        hosts.Add(host);
    }

    InternetStackHelper hostStack;
    hostStack.SetIpv4StackInstall(true);
    hostStack.SetIpv6StackInstall(false);
    hostStack.Install(hosts);

    for (uint32_t i = 0; i < hosts.GetN(); i++)
    {
        NS_LOG_DEBUG("Configuring host " << Names::FindName(hosts.Get(i)));

        Ptr<Node> host = hosts.Get(i);
        uint32_t hostIndex = hostToIndexMap[host];
        Ipv4AddressHelper hostIpv4Helper;
        std::string ipAddress = "10.0." + std::to_string(hostIndex + 1) + ".0";
        NS_LOG_DEBUG("Assigning IP " << ipAddress << ".1/24 to " << Names::FindName(host));
        hostIpv4Helper.SetBase(Ipv4Address(ipAddress.c_str()), Ipv4Mask("/24"));
        hostIpv4Helper.Assign(hostInterfaces[hostIndex]);
    }

    for (uint32_t i = 0; i < hostsVector.size(); i++)
    {
        for (uint32_t j = 0; j < hostsVector.size(); j++)
        {
            Ptr<Ipv4Interface> hostIpv4Interface = getIpv4Interface(hostInterfaces[i].Get(0));
            Ptr<Ipv4Interface> destinationIpv4Interface =
                getIpv4Interface(hostInterfaces[j].Get(0));
            addRoutesFromInterfaceAddresses(hostIpv4Interface, destinationIpv4Interface);
        }
    }

    if (dumpTraffic)
    {
        std::string tracesPath = getPath(resultsPath, "traces");
        NS_LOG_INFO("Dumping host traffic in " << tracesPath);
        std::filesystem::create_directories(tracesPath);
        p2p_host.EnablePcapAll(tracesPath + "/dump", true);
    }

    return hosts;
}

void
logBulkSendThroughput(ApplicationContainer sinks, Ptr<OutputStreamWrapper> outFile)
{
    double time = Simulator::Now().GetSeconds();

    Ptr<PacketSink> sink = DynamicCast<PacketSink>(sinks.Get(0));
    if (sink && outFile)
    {
        uint64_t bytes = sink->GetTotalRx();
        *outFile->GetStream() << time << " " << bytes << std::endl;
        outFile->GetStream()->flush();
    }

    Simulator::Schedule(Seconds(1.0), &logBulkSendThroughput, sinks, outFile);
}

void
generateWorkloadFromFile(NodeContainer hosts,
                         std::vector<int> hostsVector,
                         std::string workloadFilePath,
                         std::string congestionControl,
                         std::string resultsPath,
                         std::string mode)
{
    NS_LOG_INFO("Generating workload from file: " << workloadFilePath);
    auto workloads = WorkloadParser::parseFile(workloadFilePath);

    uint16_t qlrPort = 22222;
    uint16_t defaultPort = 20000;
    AsciiTraceHelper ascii;
    for (uint16_t i = 0; i < hosts.GetN(); i++)
    {
        Ptr<Node> host = hosts.Get(i);

        NS_LOG_DEBUG("Setting up applications for host " << Names::FindName(host));

        if (hostsVector[i] == 1)
        {
            ApplicationContainer hostTcpReceiverApp = createSinkTcpApplication(qlrPort, host);
            hostTcpReceiverApp.Start(Seconds(0.0));

            std::string ipgPath =
                getPath(getPath(resultsPath, "ipg"), Names::FindName(host) + ".ipg");
            startIpgTrace(hostTcpReceiverApp.Get(0), ipgPath, Names::FindName(host));

            ApplicationContainer hostUdpReceiverApp = createSinkUdpApplication(qlrPort, host);
            hostUdpReceiverApp.Start(Seconds(0.0));
            startIpgTrace(hostUdpReceiverApp.Get(0), ipgPath, Names::FindName(host));
            startReorderTrace(host, qlrPort);
        }
        ApplicationContainer defaultHostReceiverApp = createSinkUdpApplication(defaultPort, host);
        defaultHostReceiverApp.Start(Seconds(0.0));
    }

    for (const auto& wl : workloads)
    {
        Ptr<Node> senderHost = Names::Find<Node>("host" + std::to_string(wl.sourceId + 1));
        Ptr<Node> receiverHost = Names::Find<Node>("host" + std::to_string(wl.destinationId + 1));
        if (wl.protocol == 6)
        {
            for (uint32_t f = 0; f < wl.flowsNumber; f++)
            {
                startTcpFlow(receiverHost,
                             0,
                             senderHost,
                             wl.dstPort,
                             wl.startTime,
                             wl.endTime,
                             wl.dataRate,
                             wl.dataSize,
                             wl.packetSize,
                             resultsPath,
                             congestionControl);
            }
        }
        else if (wl.protocol == 17)
        {
            for (uint32_t f = 0; f < wl.flowsNumber; f++)
            {
                if (wl.dstPort == QLR_UDP_PORT)
                {
                    // Probes used to be workload flows: now they come from the triggers
                    // installed by installProbeTriggers, and these rows are ignored.
                    continue;
                }
                startUdpFlow(receiverHost,
                             0,
                             senderHost,
                             wl.dstPort,
                             wl.dataRate,
                             wl.packetSize,
                             wl.startTime,
                             wl.endTime,
                             wl.dataSize);
            }
        }
        else
        {
            NS_LOG_ERROR("Unknown protocol " << wl.protocol << " in workload file.");
        }
    }
}

namespace
{

struct ProbeTrigger
{
    Ptr<Socket> socket; //!< UDP socket of the host, connected to the host of the neighbor
    uint8_t dstId;      //!< destination the probe is about
};

// Triggers of each node, by node index
std::map<uint32_t, std::vector<ProbeTrigger>> probeTriggers;

void
sendProbeTriggers(uint32_t node, Time period)
{
    for (const auto& trigger : probeTriggers.at(node))
    {
        // QLR header: type, destination, value (filled in by the switch)
        const uint8_t payload[3] = {QLR_TRIGGER, trigger.dstId, 0};
        trigger.socket->Send(Create<Packet>(payload, sizeof(payload)));
    }

    Simulator::Schedule(period, &sendProbeTriggers, node, period);
}

} // namespace

void
installProbeTriggers(NodeContainer hosts, std::string triggersFilePath, Time period)
{
    // Same instant at which probing used to start in the workload files
    const Time start = Seconds(0.5);

    std::ifstream file(triggersFilePath);
    if (!file.is_open())
    {
        NS_FATAL_ERROR("Unable to open the triggers file: " << triggersFilePath);
    }
    if (!period.IsStrictlyPositive())
    {
        NS_FATAL_ERROR("The probe period must be positive");
    }

    uint32_t count = 0;
    std::string line;
    while (std::getline(file, line))
    {
        if (line.empty() || line.front() == '#')
        {
            continue;
        }

        std::stringstream ss(line);
        std::string nodeStr;
        std::string neighborStr;
        std::string dstStr;
        if (!std::getline(ss, nodeStr, ',') || !std::getline(ss, neighborStr, ',') ||
            !std::getline(ss, dstStr, ','))
        {
            NS_FATAL_ERROR("Malformed line in " << triggersFilePath << ": " << line);
        }
        uint32_t node = std::stoul(nodeStr);
        uint32_t neighbor = std::stoul(neighborStr);
        uint32_t dstId = std::stoul(dstStr);
        if (node >= hosts.GetN() || neighbor >= hosts.GetN() || dstId > 255)
        {
            NS_FATAL_ERROR("Value out of range in " << triggersFilePath << ": " << line);
        }

        Ipv4Address neighborAddress =
            hosts.Get(neighbor)->GetObject<Ipv4>()->GetAddress(1, 0).GetAddress();

        Ptr<Socket> socket = Socket::CreateSocket(hosts.Get(node), UdpSocketFactory::GetTypeId());
        socket->Bind();
        socket->Connect(InetSocketAddress(neighborAddress, QLR_UDP_PORT));

        probeTriggers[node].push_back({socket, static_cast<uint8_t>(dstId)});
        count++;
    }

    Ptr<UniformRandomVariable> phase = CreateObject<UniformRandomVariable>();
    for (const auto& item : probeTriggers)
    {
        // Uniform in [0, period)
        Time offset = NanoSeconds(static_cast<int64_t>(phase->GetValue(0, period.GetNanoSeconds())));
        // The triggers are events of the host that sends them
        Simulator::ScheduleWithContext(hosts.Get(item.first)->GetId(),
                                       start + offset,
                                       &sendProbeTriggers,
                                       item.first,
                                       period);
    }

    NS_LOG_INFO("Installed " << count << " probe triggers on " << probeTriggers.size()
                             << " nodes, period " << period.As(Time::MS));
}

void
dumpQlrCounters(NodeContainer switches,
                const std::map<Ptr<Node>, Ptr<P4SwitchNetDevice>>& p4SwitchMap,
                std::string fileName)
{
    static const std::vector<std::string> counters = {"cnt_probe_tx",
                                                      "cnt_probe_rx",
                                                      "cnt_probe_suppressed",
                                                      "cnt_fb_tx",
                                                      "cnt_fb_rx",
                                                      "cnt_fb_suppressed",
                                                      "cnt_fb_tx_cong",
                                                      "cnt_qlr_drop",
                                                      "cnt_path_change"};

    std::ofstream out(fileName);
    out << "# switch port counter packets" << std::endl;

    for (uint32_t i = 0; i < switches.GetN(); i++)
    {
        auto it = p4SwitchMap.find(switches.Get(i));
        if (it == p4SwitchMap.end() || it->second->m_p4_pipeline == nullptr)
        {
            // A switch that was never initialized has no pipeline
            continue;
        }
        Ptr<P4SwitchNetDevice> p4Device = it->second;

        for (uint32_t port = 1; port <= p4Device->GetNPorts(); port++)
        {
            for (const auto& counter : counters)
            {
                bm::MatchTableAbstract::counter_value_t bytes = 0;
                bm::MatchTableAbstract::counter_value_t packets = 0;
                auto status = p4Device->m_p4_pipeline->read_counters(0,
                                                                     "IngressPipe." + counter,
                                                                     port - 1,
                                                                     &bytes,
                                                                     &packets);
                if (status != bm::Counter::CounterErrorCode::SUCCESS)
                {
                    NS_FATAL_ERROR("Cannot read counter " << counter << " of "
                                                          << p4Device->GetName());
                }
                out << p4Device->GetName() << " " << port << " " << counter << " " << packets
                    << std::endl;
            }
        }
    }
}
