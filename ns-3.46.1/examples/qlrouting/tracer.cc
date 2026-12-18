/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/*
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
 */
#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/error-model.h"
#include "ns3/flow-monitor-helper.h"
#include "ns3/flow-monitor-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/p4-switch-module.h"

#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <tuple>

#include "tracer.h"
#include "utils.h"

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("Tracer");

std::map<uint32_t, std::map<uint32_t, bool>> firstCwnd; //!< First congestion window.
std::map<uint32_t, std::map<uint32_t, Ptr<OutputStreamWrapper>>>
    cWndStream; //!< Congestion window output stream per node and socket.
std::map<uint32_t, std::map<uint32_t, uint32_t>> cWndValue; //!< congestion window value.

uint32_t
GetNodeIdFromContext(std::string context)
{
    const std::size_t n1 = context.find_first_of('/', 1);
    const std::size_t n2 = context.find_first_of('/', n1 + 1);
    std::string nodeIdStr = context.substr(n1 + 1, n2 - n1 - 1);
    return std::stoul(nodeIdStr);
}

uint32_t
GetSocketIdFromContext(std::string context)
{
    const std::size_t n1 = context.find_first_of('/', 1);
    const std::size_t n2 = context.find_first_of('/', n1 + 1);
    const std::size_t n3 = context.find_first_of('/', n2 + 1);
    const std::size_t n4 = context.find_first_of('/', n3 + 1);
    const std::size_t n5 = context.find_first_of('/', n4 + 1);
    std::string socketIdStr = context.substr(n4 + 1, n5 - n4 - 1);
    return std::stoul(socketIdStr);
}

void
CwndTracer(std::string context, uint32_t oldval, uint32_t newval)
{
    uint32_t nodeId = GetNodeIdFromContext(context);
    uint32_t socketId = GetSocketIdFromContext(context);

    bool& first = firstCwnd.at(nodeId).at(socketId);
    std::ostream* stream = cWndStream.at(nodeId).at(socketId)->GetStream();
    if (first)
    {
        *stream << "0.0 " << oldval << std::endl;
        first = false;
    }
    *stream << Simulator::Now().GetSeconds() << " " << newval << std::endl;
    *stream << std::flush;
    cWndValue.at(nodeId).at(socketId) = newval;
}

void
TraceCwnd(std::string fileName, uint32_t nodeId, uint32_t socketId)
{
    firstCwnd[nodeId][socketId] = true;
    cWndValue[nodeId][socketId] = 0;
    cWndStream[nodeId][socketId] = Create<OutputStreamWrapper>(fileName.c_str(), std::ios::out);

    AsciiTraceHelper ascii;
    auto it = cWndStream[nodeId].find(socketId);
    if (it == cWndStream[nodeId].end())
        cWndStream[nodeId][socketId] = ascii.CreateFileStream(fileName);
    Config::Connect("/NodeList/" + std::to_string(nodeId) + "/$ns3::TcpL4Protocol/SocketList/" +
                        std::to_string(socketId) + "/CongestionWindow",
                    MakeCallback(&CwndTracer));

    
}

std::map<std::string, ThroughputWindow> ctx2tpInfo;
std::map<std::string, FILE*> tpStream;
Time period = Time::FromInteger(100, Time::Unit::MS);

void
tracePktTxNetDevice(std::string context, Ptr<const Packet> p)
{
    uint64_t lastTs = Simulator::Now().GetNanoSeconds();
    uint32_t pktSize = p->GetSize() * 8;

    Ptr<Packet> pCopy = p->Copy();
    PppHeader pppHdr;
    pCopy->RemoveHeader(pppHdr);
    Ipv4Header ipHdr;
    uint8_t proto = 0;
    if (pCopy->PeekHeader(ipHdr)) // returns true/false or just fills header (call is valid)
    {
        proto = ipHdr.GetProtocol();
    }

    if (proto != 6 && proto != 17)
        return;

    pCopy->RemoveHeader(ipHdr);

    uint16_t srcPort = 0;
    uint16_t dstPort = 0;
    if (proto == 6) // TCP
    {
        TcpHeader tcpHdr;
        if (!pCopy->PeekHeader(tcpHdr))
            return;
        srcPort = tcpHdr.GetSourcePort();
        dstPort = tcpHdr.GetDestinationPort();
    }
    else // UDP
    {
        UdpHeader udpHdr;
        if (!pCopy->PeekHeader(udpHdr))
            return;
        srcPort = udpHdr.GetSourcePort();
        dstPort = udpHdr.GetDestinationPort();
    }

    if (srcPort != 22222 && dstPort != 22222) // Only trace protected flows
        return;

    auto ctxIt = ctx2tpInfo.find(context);
    if (ctxIt == ctx2tpInfo.end())
    {
        return;
    }
    ThroughputWindow& window = ctxIt->second;
    if (!window.started)
    {
        /* First packet of the window, store the current time and the first size in bits */
        window.started = true;
        window.startTs = lastTs;
        window.bits = pktSize;
    }
    else
    {
        /* The window is open, check if we have reached the interval */
        Time interval(lastTs - window.startTs);
        window.bits += pktSize;
        if (interval.Compare(period) >= 0)
        {
            /* Yes, compute the bps and store it */
            double bps = window.bits * (1000000.0 / interval.GetMicroSeconds());
            FILE* stream = tpStream.at(context);
            fprintf(stream, "%f %f\n", Simulator::Now().GetSeconds(), bps);
            fflush(stream);

            /* Close the window so it can restart for the next period */
            window.started = false;
        }
    }
}

void
startThroughputPortTrace(std::string fileName, uint32_t nodeId, uint32_t ifaceId)
{
    std::string nsString = "/NodeList/" + std::to_string(nodeId) + "/DeviceList/" +
                           std::to_string(ifaceId) + "/$ns3::PointToPointNetDevice/MacRx";

    NS_LOG_DEBUG("Connecting to " << nsString << " for throughput tracking"); 

    auto it = tpStream.find(nsString);
    if (it == tpStream.end())
        tpStream[nsString] = fopen(fileName.c_str(), "w");
    ctx2tpInfo[nsString];

    Config::Connect(nsString, MakeCallback(&tracePktTxNetDevice));
}

void
startThroughputTrace(Ptr<Node> node, float startTime, std::string resultsPath)
{   
    for (uint32_t i = 0; i < node->GetNDevices(); ++i)
    {
        std::string throughputFileName = Names::FindName(node) + "-" + std::to_string(i) + ".tp";
        std::string throughputPath = getPath(resultsPath, throughputFileName);
        Simulator::Schedule(Seconds(startTime + 0.1),
                            &startThroughputPortTrace,
                            throughputPath,
                            node->GetId(),
                            i);
    }
}


/* Functions to track TCP Retransmissions */
std::map<std::string, std::pair<SequenceNumber32, uint32_t>> ctx2rtxInfo;
std::map<std::string, FILE*> rtxStream;
Time rtxPeriod = Time::FromInteger(10, Time::Unit::MS);

void
tcpRx(std::string context,
      const Ptr<const Packet> p,
      const TcpHeader& hdr,
      const Ptr<const TcpSocketBase> skt)
{
    auto it = ctx2rtxInfo.find(context);
    if (it == ctx2rtxInfo.end())
    {
        return;
    }

    SequenceNumber32 currSeqno = hdr.GetSequenceNumber();

    if (currSeqno <= (*it).second.first)
    {
        (*it).second.second++;
        FILE* stream = rtxStream.at(context);
        fprintf(stream, "%f %d\n", Simulator::Now().GetSeconds(), (*it).second.second);
        fflush(stream);
    }
    else
    {
        (*it).second.first = currSeqno;
    }
}

void
startTcpRtx(Ptr<Node> node, std::string fileName, uint32_t socketId)
{
    std::string nsString = "/NodeList/" + std::to_string(node->GetId()) +
                           "/$ns3::TcpL4Protocol/SocketList/" + std::to_string(socketId) + "/Tx";

    NS_LOG_DEBUG("Connecting to " << nsString << " for TCP Retransmission tracking");
    auto fileIt = rtxStream.find(nsString);
    if (fileIt == rtxStream.end())
        rtxStream[nsString] = fopen(fileName.c_str(), "w");

    auto seqnoIt = ctx2rtxInfo.find(nsString);
    if (seqnoIt == ctx2rtxInfo.end())
    {
        SequenceNumber32 prevSeqno(0);
        ctx2rtxInfo[nsString] = std::make_pair(prevSeqno, 0);
    }

    Config::Connect(nsString, MakeCallback(&tcpRx));
}

/* Functions to track the inter-packet gap (IPG) of TCP connections at the receiver */
std::map<std::string, std::map<std::string, uint64_t>> ctx2lastIpgTs;
std::map<std::string, FILE*> ipgStream;

void
ipgRxTrace(std::string context, Ptr<const Packet> p, const Address& from)
{
    auto streamIt = ipgStream.find(context);
    if (streamIt == ipgStream.end())
        return;

    std::string src = "unknown";
    if (InetSocketAddress::IsMatchingType(from))
    {
        InetSocketAddress inet = InetSocketAddress::ConvertFrom(from);
        std::ostringstream oss;
        oss << inet.GetIpv4() << ":" << inet.GetPort();
        src = oss.str();
    }

    uint64_t now = Simulator::Now().GetNanoSeconds();

    std::map<std::string, uint64_t>& lastTs = ctx2lastIpgTs.at(context);
    auto lastIt = lastTs.find(src);
    if (lastIt != lastTs.end())
    {
        double ipgMs = (now - lastIt->second) * 1e-6;
        fprintf(streamIt->second, "%f %f %s\n", Simulator::Now().GetSeconds(), ipgMs, src.c_str());
        fflush(streamIt->second);
    }

    lastTs[src] = now;
    recordGoodput(context, src, p->GetSize());
}

void
startIpgTrace(Ptr<Application> sinkApp, std::string fileName, std::string context)
{
    std::filesystem::path filePath(fileName);
    std::filesystem::create_directories(filePath.parent_path());

    auto it = ipgStream.find(context);
    if (it == ipgStream.end())
        ipgStream[context] = fopen(fileName.c_str(), "w");
    ctx2lastIpgTs[context];

    NS_LOG_DEBUG("Connecting to " << context << " sink for IPG tracking, saving to " << fileName);
    sinkApp->TraceConnect("Rx", context, MakeCallback(&ipgRxTrace));
}

/* Reordering of the protected packets, measured at the receiving host.
 *
 * The IPv4 identification of ns-3 grows by one for every packet a host sends
 * to a destination with a given protocol, retransmissions included, so it
 * gives the order in which the packets of a flow were sent. A packet is
 * reordered when it arrives after a packet of its flow that was sent later
 * (RFC 4737). Its extent is the number of those packets, its lateness the time
 * since the first of them arrived. */
namespace
{

// Arrivals remembered per flow: the extent and the lateness of a packet look
// no farther back than this. Half the range of the 16-bit identification.
const std::size_t REORDER_WINDOW = 16384;
const uint32_t REORDER_DUPTHRESH = 3;    //!< Extent that triggers a TCP fast retransmit.

struct ReorderArrival
{
    uint16_t id;
    int64_t ts;
};

struct ReorderFlow
{
    bool started{false};
    uint16_t maxId{0};
    uint64_t packets{0};
    uint64_t bytes{0};
    uint64_t reordered{0};
    uint64_t reorderedDupThresh{0};
    uint64_t extentSum{0};
    uint32_t extentMax{0};
    int64_t lateSumNs{0};
    int64_t lateMaxNs{0};
    std::deque<ReorderArrival> window;
};

// Source address and port, destination address and port, protocol.
typedef std::tuple<uint32_t, uint16_t, uint32_t, uint16_t, uint8_t> ReorderKey;

struct ReorderHost
{
    std::string name;
    uint16_t dstPort{0};
    std::map<ReorderKey, ReorderFlow> flows;
};

std::map<uint32_t, ReorderHost> reorderHosts;

struct GoodputFlow
{
    uint64_t bytes{0};
    int64_t firstNs{0};
    int64_t lastNs{0};
};

std::map<std::string, std::map<std::string, GoodputFlow>> ctx2goodput;

} // namespace

void
reorderIpRx(std::string context, Ptr<const Packet> p, Ptr<Ipv4> ipv4, uint32_t interface)
{
    auto hostIt = reorderHosts.find(GetNodeIdFromContext(context));
    if (hostIt == reorderHosts.end())
    {
        return;
    }
    ReorderHost& host = hostIt->second;

    Ptr<Packet> packet = p->Copy();
    Ipv4Header ip;
    if (packet->RemoveHeader(ip) == 0 || ip.GetFragmentOffset() != 0)
    {
        return;
    }

    uint16_t srcPort = 0;
    uint16_t dstPort = 0;
    if (ip.GetProtocol() == 6)
    {
        TcpHeader tcp;
        if (packet->RemoveHeader(tcp) == 0)
        {
            return;
        }
        srcPort = tcp.GetSourcePort();
        dstPort = tcp.GetDestinationPort();
    }
    else if (ip.GetProtocol() == 17)
    {
        UdpHeader udp;
        if (packet->RemoveHeader(udp) == 0)
        {
            return;
        }
        srcPort = udp.GetSourcePort();
        dstPort = udp.GetDestinationPort();
    }
    else
    {
        return;
    }

    // Only the data packets of the protected flows: no pure ACKs.
    if (dstPort != host.dstPort || packet->GetSize() == 0)
    {
        return;
    }

    ReorderKey key(ip.GetSource().Get(),
                   srcPort,
                   ip.GetDestination().Get(),
                   dstPort,
                   ip.GetProtocol());
    ReorderFlow& flow = host.flows[key];
    const uint16_t id = ip.GetIdentification();
    const int64_t now = Simulator::Now().GetNanoSeconds();

    flow.packets++;
    flow.bytes += packet->GetSize();

    if (!flow.started)
    {
        flow.started = true;
        flow.maxId = id;
    }
    else
    {
        // Serial number arithmetic: the identification wraps at 16 bits.
        const int16_t ahead = static_cast<int16_t>(id - flow.maxId);
        if (ahead > 0)
        {
            flow.maxId = id;
        }
        else if (ahead < 0)
        {
            uint32_t extent = 0;
            int64_t firstTs = now;
            for (const ReorderArrival& arrival : flow.window)
            {
                if (static_cast<int16_t>(arrival.id - id) > 0)
                {
                    if (extent == 0)
                    {
                        firstTs = arrival.ts;
                    }
                    extent++;
                }
            }
            const int64_t late = now - firstTs;
            flow.reordered++;
            if (extent >= REORDER_DUPTHRESH)
            {
                flow.reorderedDupThresh++;
            }
            flow.extentSum += extent;
            flow.extentMax = std::max(flow.extentMax, extent);
            flow.lateSumNs += late;
            flow.lateMaxNs = std::max(flow.lateMaxNs, late);
        }
    }

    flow.window.push_back({id, now});
    if (flow.window.size() > REORDER_WINDOW)
    {
        flow.window.pop_front();
    }
}

void
startReorderTrace(Ptr<Node> host, uint16_t dstPort)
{
    ReorderHost& state = reorderHosts[host->GetId()];
    state.name = Names::FindName(host);
    state.dstPort = dstPort;

    std::string nsString =
        "/NodeList/" + std::to_string(host->GetId()) + "/$ns3::Ipv4L3Protocol/Rx";
    NS_LOG_DEBUG("Connecting to " << nsString << " for reordering tracking");
    Config::Connect(nsString, MakeCallback(&reorderIpRx));
}

void
dumpReordering(std::string fileName)
{
    std::ofstream out(fileName);
    out << "# host src sport dst dport proto packets bytes reordered reordered_ge"
        << REORDER_DUPTHRESH << " extent_sum extent_max late_sum_ms late_max_ms\n";
    for (const auto& hostEntry : reorderHosts)
    {
        const ReorderHost& host = hostEntry.second;
        for (const auto& flowEntry : host.flows)
        {
            const ReorderKey& key = flowEntry.first;
            const ReorderFlow& flow = flowEntry.second;
            out << host.name << " " << Ipv4Address(std::get<0>(key)) << " " << std::get<1>(key)
                << " " << Ipv4Address(std::get<2>(key)) << " " << std::get<3>(key) << " "
                << (std::get<4>(key) == 6 ? "tcp" : "udp") << " " << flow.packets << " "
                << flow.bytes << " " << flow.reordered << " " << flow.reorderedDupThresh << " "
                << flow.extentSum << " " << flow.extentMax << " " << std::fixed
                << std::setprecision(6) << flow.lateSumNs * 1e-6 << " " << flow.lateMaxNs * 1e-6
                << "\n";
        }
    }
}

/* Bytes delivered in order to the receiving application by each source: the
 * goodput of the protected flows. */
void
recordGoodput(const std::string& context, const std::string& src, uint32_t bytes)
{
    GoodputFlow& flow = ctx2goodput[context][src];
    const int64_t now = Simulator::Now().GetNanoSeconds();
    if (flow.bytes == 0)
    {
        flow.firstNs = now;
    }
    flow.bytes += bytes;
    flow.lastNs = now;
}

void
dumpGoodput(std::string fileName)
{
    std::ofstream out(fileName);
    out << "# host src bytes first_s last_s\n";
    for (const auto& hostEntry : ctx2goodput)
    {
        for (const auto& flowEntry : hostEntry.second)
        {
            const GoodputFlow& flow = flowEntry.second;
            out << hostEntry.first << " " << flowEntry.first << " " << flow.bytes << " "
                << std::fixed << std::setprecision(6) << flow.firstNs * 1e-9 << " "
                << flow.lastNs * 1e-9 << "\n";
        }
    }
}
