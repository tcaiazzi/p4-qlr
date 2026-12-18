#ifndef TRACER_H
#define TRACER_H

#include "ns3/core-module.h"
#include "ns3/network-module.h"
#include "ns3/internet-module.h"
#include <map>
#include <string>
#include <cstdio>

using namespace ns3;

// Declare tracer globals
extern std::map<uint32_t, std::map<uint32_t, bool>> firstCwnd;
extern std::map<uint32_t, std::map<uint32_t, Ptr<OutputStreamWrapper>>> cWndStream;
extern std::map<uint32_t, std::map<uint32_t, uint32_t>> cWndValue;

struct ThroughputWindow
{
    bool started{false};
    uint64_t startTs{0};
    uint64_t bits{0};
};

extern std::map<std::string, ThroughputWindow> ctx2tpInfo;
extern std::map<std::string, FILE*> tpStream;
extern Time period;

extern std::map<std::string, std::pair<SequenceNumber32, uint32_t>> ctx2rtxInfo;
extern std::map<std::string, FILE*> rtxStream;
extern Time rtxPeriod;

extern std::map<std::string, std::map<std::string, uint64_t>> ctx2lastIpgTs;
extern std::map<std::string, FILE*> ipgStream;

// Function declarations
uint32_t GetNodeIdFromContext(std::string context);
uint32_t GetSocketIdFromContext(std::string context);
void CwndTracer(std::string context, uint32_t oldval, uint32_t newval);
void TraceCwnd(std::string fileName, uint32_t nodeId, uint32_t socketId);
void tracePktTxNetDevice(std::string context, Ptr<const Packet> p);
void startThroughputPortTrace(std::string fileName, uint32_t nodeId, uint32_t ifaceId);
void startThroughputTrace(Ptr<Node> node, float startTime, std::string resultsPath);
void tcpRx(std::string context, const Ptr<const Packet> p, const TcpHeader& hdr, const Ptr<const TcpSocketBase> skt);
void startTcpRtx(Ptr<Node> node, std::string fileName, uint32_t socketId);
void recordGoodput(const std::string& context, const std::string& src, uint32_t bytes);
void ipgRxTrace(std::string context, Ptr<const Packet> p, const Address& from);
void startIpgTrace(Ptr<Application> sinkApp, std::string fileName, std::string context);
void reorderIpRx(std::string context, Ptr<const Packet> p, Ptr<Ipv4> ipv4, uint32_t interface);
void startReorderTrace(Ptr<Node> host, uint16_t dstPort);
void dumpReordering(std::string fileName);
void dumpGoodput(std::string fileName);

#endif