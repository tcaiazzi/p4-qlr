/*
 * Copyright (c) 2023 State Key Laboratory for Novel Software Technology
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
 * Author: Songyuan Bai <i@f5soft.site>
 */

/**
 * \file
 * \ingroup mtp
 *  Implementation of classes ns3::MtpInterface
 */

#include "mtp-interface.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

#include "ns3/assert.h"
#include "ns3/config.h"
#include "ns3/log.h"
#include "ns3/string.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

// ---------------------------------------------------------------------------
// Waiting helpers (speed work, December 2026).
//
// MtpWait: a waiting thread spins with the CPU "pause" hint for a bounded time,
// then sleeps on a futex until the releasing thread bumps the epoch word
// (MtpRelease). ASTRA_MTP_SPIN_US sets the spin time of the worker threads
// (default 50 us), ASTRA_MTP_MAIN_SPIN_US that of the main thread at the two
// barriers (default 1000 us); 0 = spin forever, never sleep. Protocol: the
// releaser first makes the condition true, then bumps the epoch, then reads the
// count of sleepers and wakes them only if it is not zero. The waiter reads the
// epoch, counts itself as a sleeper, checks the condition once more and sleeps
// only while the epoch still has the value it read (the kernel compares). A
// 2 ms timeout turns a missed wake, should one ever happen, into a delay instead
// of a hang. Waiting decides only when a thread runs, never what it runs, so
// results do not depend on it.
// ---------------------------------------------------------------------------
static int64_t g_spinNs = 50000;
static int64_t g_mainSpinNs = 1000000;
static std::atomic<uint32_t> g_stageEpoch{0}; // bumped by main when it opens a stage or ends the run
static std::atomic<uint32_t> g_doneEpoch{0};  // bumped by the thread that finishes a stage's last LP
static std::atomic<uint32_t> g_parkedWorkers{0};
static std::atomic<uint32_t> g_mainParked{0};

template <typename Ready>
static inline void
MtpWait(Ready ready, std::atomic<uint32_t>& epoch, std::atomic<uint32_t>& parked, int64_t spinNs)
{
    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t n = 1; !ready(); n++)
    {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
        if (spinNs == 0 || (n & 255) != 0 ||
            std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(spinNs))
        {
            continue;
        }
        const uint32_t e = epoch.load(std::memory_order_seq_cst); // read before the last check
        parked.fetch_add(1, std::memory_order_seq_cst);
        if (!ready())
        {
            const timespec timeout{0, 2000000};
            syscall(SYS_futex,
                    reinterpret_cast<uint32_t*>(&epoch),
                    FUTEX_WAIT_PRIVATE,
                    e,
                    &timeout,
                    nullptr,
                    0);
        }
        parked.fetch_sub(1, std::memory_order_seq_cst);
    }
}

static inline void
MtpRelease(std::atomic<uint32_t>& epoch, std::atomic<uint32_t>& parked)
{
    epoch.fetch_add(1, std::memory_order_seq_cst);
    if (parked.load(std::memory_order_seq_cst) != 0)
    {
        syscall(SYS_futex,
                reinterpret_cast<uint32_t*>(&epoch),
                FUTEX_WAKE_PRIVATE,
                INT_MAX,
                nullptr,
                nullptr,
                0);
    }
}

// Count one finished LP of the current stage; the thread that finishes the last
// one wakes the main thread if it sleeps at the barrier.
static inline void
MtpItemDone(std::atomic<uint32_t>& finished, uint32_t count)
{
    if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == count)
    {
        MtpRelease(g_doneEpoch, g_mainParked);
    }
}

// Next() and isLocalFinished() of every LP except the public one, written by the
// thread that ran the LP's ReceiveMessages, right after it. Nothing changes an
// LP between its ReceiveMessages and CalculateSmallestTime, so these are the
// values CalculateSmallestTime used to read from the LPs one by one.
static std::vector<int64_t> g_lpNext;
static std::vector<uint8_t> g_lpDone; // bytes, not vector<bool>: written by several threads

static inline void
MtpPublishNext(const LogicalProcess* system)
{
    const uint32_t id = system->GetSystemId();
    g_lpNext[id] = system->Next().GetTimeStep();
    g_lpDone[id] = system->isLocalFinished() ? 1 : 0;
}

static void
MtpSpinInit()
{
    const char* spin = std::getenv("ASTRA_MTP_SPIN_US");
    if (spin != nullptr)
    {
        g_spinNs = std::strtoll(spin, nullptr, 10) * 1000;
    }
    const char* mainSpin = std::getenv("ASTRA_MTP_MAIN_SPIN_US");
    if (mainSpin != nullptr)
    {
        g_mainSpinNs = std::strtoll(mainSpin, nullptr, 10) * 1000;
    }
}

NS_LOG_COMPONENT_DEFINE("MtpInterface");

void
MtpInterface::Enable()
{
#ifdef NS3_MPI
    GlobalValue::Bind("SimulatorImplementationType", StringValue("ns3::HybridSimulatorImpl"));
#else
    GlobalValue::Bind("SimulatorImplementationType",
                      StringValue("ns3::MultithreadedSimulatorImpl"));
#endif
    g_enabled = true;
}

void
MtpInterface::Enable(const uint32_t threadCount)
{
#ifdef NS3_MPI
    Config::SetDefault("ns3::HybridSimulatorImpl::MaxThreads", UintegerValue(threadCount));
#else
    Config::SetDefault("ns3::MultithreadedSimulatorImpl::MaxThreads", UintegerValue(threadCount));
#endif
    MtpInterface::Enable();
}

void
MtpInterface::Enable(const uint32_t threadCount, const uint32_t systemCount)
{
    NS_ASSERT_MSG(threadCount > 0, "There must be at least one thread");

    // Deterministic same-tick tie-break by node-id under MTP (set before
    // any node/event exists, read-only during Run -> no race). Serial leaves it false.
    g_schedTieBreakByContext = true;

    // called by manual partition
    if (!g_enabled)
    {
        GlobalValue::Bind("SimulatorImplementationType",
                          StringValue("ns3::MultithreadedSimulatorImpl"));
    }

    // set size
    g_threadCount = threadCount;
    g_systemCount = systemCount;

    // allocate systems
    g_systems = new LogicalProcess[g_systemCount + 1]; // include the public LP
    for (uint32_t i = 0; i <= g_systemCount; i++)
    {
        g_systems[i].Enable(i, g_systemCount + 1);
    }

    StringValue s;
    g_sortMethod.GetValue(s);
    if (s.Get() == "ByExecutionTime")
    {
        g_sortFunc = SortByExecutionTime;
    }
    else if (s.Get() == "ByPendingEventCount")
    {
        g_sortFunc = SortByPendingEventCount;
    }
    else if (s.Get() == "ByEventCount")
    {
        g_sortFunc = SortByEventCount;
    }
    else if (s.Get() == "BySimulationTime")
    {
        g_sortFunc = SortBySimulationTime;
    }

    UintegerValue ui;
    g_sortPeriod.GetValue(ui);
    if (ui.Get() == 0)
    {
        g_period = std::ceil(std::log2(g_systemCount) / 4 + 1);
        NS_LOG_INFO("Secheduling period is automatically set to " << g_period);
    }
    else
    {
        g_period = ui.Get();
    }

    // create a thread local storage key
    // so that we can access the currently assigned LP of each thread
    pthread_key_create(&g_key, nullptr);
    pthread_setspecific(g_key, &g_systems[0]);
}

void
MtpInterface::EnableNew(const uint32_t newSystemCount)
{
    const LogicalProcess* oldSystems = g_systems;
    g_systems = new LogicalProcess[g_systemCount + newSystemCount + 1];
    for (uint32_t i = 0; i <= g_systemCount; i++)
    {
        g_systems[i] = oldSystems[i];
    }
    delete[] oldSystems;

    g_systemCount += newSystemCount;
    for (uint32_t i = 0; i <= g_systemCount; i++)
    {
        g_systems[i].Enable(i, g_systemCount + 1);
    }

    UintegerValue ui;
    g_sortPeriod.GetValue(ui);
    if (ui.Get() == 0)
    {
        g_period = std::ceil(std::log2(g_systemCount) / 4 + 1);
        NS_LOG_INFO("Secheduling period is automatically set to " << g_period);
    }
    else
    {
        g_period = ui.Get();
    }

    // create a thread local storage key
    // so that we can access the currently assigned LP of each thread
    pthread_key_create(&g_key, nullptr);
    pthread_setspecific(g_key, &g_systems[0]);
}

void
MtpInterface::EnableNew(const uint32_t threadCount, const uint32_t newSystemCount)
{
    g_threadCount = threadCount;
    EnableNew(newSystemCount);
}

void
MtpInterface::Disable()
{
    g_threadCount = 0;
    g_systemCount = 0;
    g_sortFunc = nullptr;
    g_globalFinished = false;
    delete[] g_systems;
    delete[] g_threads;
    delete[] g_sortedSystemIndices;
}

void
MtpInterface::Run()
{
    RunBefore();
    while (!g_globalFinished)
    {
        ProcessOneRound();
        CalculateSmallestTime();
    }
    RunAfter();
}

void
MtpInterface::RunBefore()
{
    CalculateLookAhead();

    // LP index for sorting & holding worker threads
    g_sortedSystemIndices = new uint32_t[g_systemCount];
    for (uint32_t i = 0; i < g_systemCount; i++)
    {
        g_sortedSystemIndices[i] = i + 1;
    }
    g_systemIndex.store(g_systemCount, std::memory_order_release);

    // published Next() per LP; every LP rewrites its entry in each receive stage
    // before CalculateSmallestTime reads it
    g_lpNext.assign(g_systemCount + 1, Time::Max().GetTimeStep());
    g_lpDone.assign(g_systemCount + 1, 1);

    MtpSpinInit();

    // start threads
    g_threads = new pthread_t[g_threadCount - 1]; // exclude the main thread
    for (uint32_t i = 0; i < g_threadCount - 1; i++)
    {
        pthread_create(&g_threads[i], nullptr, ThreadFunc, nullptr);
    }
}


void
MtpInterface::ProcessOneRound()
{
    // assign logical process to threads

    // determine the priority of logical processes
    if (g_sortFunc != nullptr && g_round++ % g_period == 0)
    {
        std::sort(g_sortedSystemIndices, g_sortedSystemIndices + g_systemCount, g_sortFunc);
    }

    // stage 1: process events
    g_recvMsgStage = false;
    g_finishedSystemCount.store(0, std::memory_order_relaxed);
    g_systemIndex.store(0, std::memory_order_release);
    MtpRelease(g_stageEpoch, g_parkedWorkers);
    // main thread also needs to process an LP to reduce an extra thread overhead
    while (true)
    {
        uint32_t index = g_systemIndex.fetch_add(1, std::memory_order_acquire);
        if (index >= g_systemCount)
        {
            break;
        }
        LogicalProcess* system = &g_systems[g_sortedSystemIndices[index]];
        system->ProcessOneRound();
        MtpItemDone(g_finishedSystemCount, g_systemCount);
    }

    // logical process barriar synchronization
    MtpWait([] { return g_finishedSystemCount.load(std::memory_order_acquire) == g_systemCount; },
            g_doneEpoch,
            g_mainParked,
            g_mainSpinNs);

    // stage 2: process the public LP
    g_systems[0].ProcessOneRound();

    // stage 3: receive messages
    g_recvMsgStage = true;
    g_finishedSystemCount.store(0, std::memory_order_relaxed);
    g_systemIndex.store(0, std::memory_order_release);
    MtpRelease(g_stageEpoch, g_parkedWorkers);
    while (true)
    {
        uint32_t index = g_systemIndex.fetch_add(1, std::memory_order_acquire);
        if (index >= g_systemCount)
        {
            break;
        }
        LogicalProcess* system = &g_systems[g_sortedSystemIndices[index]];
        system->ReceiveMessages();
        MtpPublishNext(system);
        MtpItemDone(g_finishedSystemCount, g_systemCount);
    }

    // logical process barriar synchronization
    MtpWait([] { return g_finishedSystemCount.load(std::memory_order_acquire) == g_systemCount; },
            g_doneEpoch,
            g_mainParked,
            g_mainSpinNs);
}

void
MtpInterface::CalculateSmallestTime()
{
    // update smallest time: the public LP directly, every other LP from the value it
    // published right after its ReceiveMessages (the same Next() as reading it here)
    g_smallestTime = Time::Max() / 2;
    g_nextPublicTime = g_systems[0].Next();
    if (g_nextPublicTime < g_smallestTime)
    {
        g_smallestTime = g_nextPublicTime;
    }
    int64_t smallest = g_smallestTime.GetTimeStep();
    for (uint32_t i = 1; i <= g_systemCount; i++)
    {
        smallest = std::min(smallest, g_lpNext[i]);
    }
    if (smallest < g_smallestTime.GetTimeStep())
    {
        g_smallestTime = TimeStep(smallest);
    }

    // test if global finished
    bool globalFinished = g_systems[0].isLocalFinished();
    for (uint32_t i = 1; i <= g_systemCount; i++)
    {
        globalFinished &= (g_lpDone[i] != 0);
    }
    g_globalFinished = globalFinished;
}

void
MtpInterface::RunAfter()
{
    // global finished, terminate threads
    g_systemIndex.store(0, std::memory_order_release);
    MtpRelease(g_stageEpoch, g_parkedWorkers);
    for (uint32_t i = 0; i < g_threadCount - 1; i++)
    {
        pthread_join(g_threads[i], nullptr);
    }
}

bool
MtpInterface::isEnabled()
{
    return g_enabled;
}

bool
MtpInterface::isPartitioned()
{
    return g_threadCount != 0;
}

void
MtpInterface::CalculateLookAhead()
{
    for (uint32_t i = 1; i <= g_systemCount; i++)
    {
        g_systems[i].CalculateLookAhead();
    }
}

void*
MtpInterface::ThreadFunc(void* arg)
{
    while (!g_globalFinished)
    {
        uint32_t index = g_systemIndex.fetch_add(1, std::memory_order_acquire);
        if (index >= g_systemCount)
        {
            // wait for the next stage (or the end of the run, RunAfter)
            MtpWait([] { return g_systemIndex.load(std::memory_order_acquire) < g_systemCount; },
                    g_stageEpoch,
                    g_parkedWorkers,
                    g_spinNs);
            continue;
        }
        LogicalProcess* system = &g_systems[g_sortedSystemIndices[index]];
        if (g_recvMsgStage)
        {
            system->ReceiveMessages();
            MtpPublishNext(system);
        }
        else
        {
            system->ProcessOneRound();
        }
        MtpItemDone(g_finishedSystemCount, g_systemCount);
    }
    return nullptr;
}

bool
MtpInterface::SortByExecutionTime(const uint32_t& i, const uint32_t& j)
{
    return g_systems[i].GetExecutionTime() > g_systems[j].GetExecutionTime();
}

bool
MtpInterface::SortByEventCount(const uint32_t& i, const uint32_t& j)
{
    return g_systems[i].GetEventCount() > g_systems[j].GetEventCount();
}

bool
MtpInterface::SortByPendingEventCount(const uint32_t& i, const uint32_t& j)
{
    return g_systems[i].GetPendingEventCount() > g_systems[j].GetPendingEventCount();
}

bool
MtpInterface::SortBySimulationTime(const uint32_t& i, const uint32_t& j)
{
    return g_systems[i].Now() > g_systems[j].Now();
}

bool (*MtpInterface::g_sortFunc)(const uint32_t&, const uint32_t&) = nullptr;

GlobalValue MtpInterface::g_sortMethod =
    GlobalValue("PartitionSchedulingMethod",
                "The scheduling method to determine which partition runs first",
                StringValue("ByExecutionTime"),
                MakeStringChecker());

GlobalValue MtpInterface::g_sortPeriod = GlobalValue("PartitionSchedulingPeriod",
                                                     "The scheduling period of partitions",
                                                     UintegerValue(0),
                                                     MakeUintegerChecker<uint32_t>(0));

uint32_t MtpInterface::g_period = 0;

pthread_t* MtpInterface::g_threads = nullptr;

LogicalProcess* MtpInterface::g_systems = nullptr;

uint32_t MtpInterface::g_threadCount = 0;

uint32_t MtpInterface::g_systemCount = 0;

uint32_t* MtpInterface::g_sortedSystemIndices = nullptr;

std::atomic<uint32_t> MtpInterface::g_systemIndex;

std::atomic<uint32_t> MtpInterface::g_finishedSystemCount;

uint32_t MtpInterface::g_round = 0;
std::atomic<uint64_t> MtpInterface::g_xlpPastClamps(0);

Time MtpInterface::g_smallestTime = TimeStep(0);

Time MtpInterface::g_nextPublicTime = TimeStep(0);

bool MtpInterface::g_recvMsgStage = false;

bool MtpInterface::g_globalFinished = false;

bool MtpInterface::g_enabled = false;

pthread_key_t MtpInterface::g_key;

std::atomic<bool> MtpInterface::g_inCriticalSection(false);

} // namespace ns3
