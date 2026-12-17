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
 *  Implementation of classes ns3::LogicalProcess
 */

#include "logical-process.h"

#include "mtp-interface.h"

#include "ns3/channel.h"
#include "ns3/node-container.h"
#include "ns3/simulator.h"

#include <algorithm>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("LogicalProcess");

LogicalProcess::LogicalProcess()
    : m_systemId(0),
      m_systemCount(0),
      m_stop(false),
      m_uid(EventId::UID::VALID),
      m_currentContext(Simulator::NO_CONTEXT),
      m_currentUid(0),
      m_currentTs(0),
      m_eventCount(0),
      m_pendingEventCount(0),
      m_events(nullptr),
      m_lookAhead(TimeStep(0))
{
}

LogicalProcess::~LogicalProcess()
{
    NS_LOG_INFO("system " << m_systemId << " finished with event count " << m_eventCount);

    // if others hold references to event list, do not unref events
    if (m_events->GetReferenceCount() == 1)
    {
        while (!m_events->IsEmpty())
        {
            Scheduler::Event next = m_events->RemoveNext();
            next.impl->Unref();
        }
    }
}

void
LogicalProcess::Enable(const uint32_t systemId, const uint32_t systemCount)
{
    m_systemId = systemId;
    m_systemCount = systemCount;
    // One mailbox per sending LP (system IDs 0 .. systemCount - 1), created before any event is
    // sent: ScheduleWithContext() writes into the remote LP's mailbox from the sender's thread, so
    // the container must never grow while the threads run. Each sender writes only its own slot.
    m_mailbox.resize(systemCount);
}

void
LogicalProcess::CalculateLookAhead()
{
    NS_LOG_FUNCTION(this);

    if (m_systemId == 0)
    {
        m_lookAhead = TimeStep(0); // No lookahead for the public LP
    }
    else
    {
        m_lookAhead = Time::Max() / 2 - TimeStep(1);
        NodeContainer c = NodeContainer::GetGlobal();
        for (auto iter = c.Begin(); iter != c.End(); ++iter)
        {
#ifdef NS3_MPI
            // for hybrid simulation, the left 16-bit indicates local system ID,
            // and the right 16-bit indicates global system ID (MPI rank)
            if (((*iter)->GetSystemId() >> 16) != m_systemId)
            {
                continue;
            }
#else
            if ((*iter)->GetSystemId() != m_systemId)
            {
                continue;
            }
#endif
            for (uint32_t i = 0; i < (*iter)->GetNDevices(); ++i)
            {
                Ptr<NetDevice> localNetDevice = (*iter)->GetDevice(i);
                // only works for p2p links currently
                if (!localNetDevice->IsPointToPoint())
                {
                    continue;
                }
                Ptr<Channel> channel = localNetDevice->GetChannel();
                if (!channel)
                {
                    continue;
                }
                // grab the adjacent node
                Ptr<Node> remoteNode;
                if (channel->GetDevice(0) == localNetDevice)
                {
                    remoteNode = (channel->GetDevice(1))->GetNode();
                }
                else
                {
                    remoteNode = (channel->GetDevice(0))->GetNode();
                }
                // if it's not remote, don't consider it
                if (remoteNode->GetSystemId() == m_systemId)
                {
                    continue;
                }
                // compare delay on the channel with current value of m_lookAhead.
                // if delay on channel is smaller, make it the new lookAhead.
                TimeValue delay;
                channel->GetAttribute("Delay", delay);
                if (delay.Get() < m_lookAhead)
                {
                    m_lookAhead = delay.Get();
                }
            }
        }
    }

    NS_LOG_INFO("lookahead of system " << m_systemId << " is set to " << m_lookAhead.GetTimeStep());
}

void
LogicalProcess::ReceiveMessages()
{
    NS_LOG_FUNCTION(this);

    m_pendingEventCount = 0;
    // Deliver one received event: clamp, give it the next uid, insert it.
    auto deliver = [this](Scheduler::Event& ev) {
        // A cross-LP event whose target tick is in this receiver's
        // past would rewind m_currentTs in ProcessOneRound (no guard there) ->
        // premature completion. Happens when the delivery delay < this LP's
        // lookahead (e.g. the re-homed qp_finish completion delivered with
        // delay 0 onto a coarse/DCI-only-cut LP). Clamp forward to the
        // receiver's current time ("deliver now, never in the past") and count
        // it. This runs on the receiver's own thread at the inter-round sync
        // point, so m_currentTs is stable (not racy). Clamping only moves the
        // event >= its intended tick, preserving never-below-oracle. Normal
        // packet events (delay >= lookahead) never trip this.
        if (ev.key.m_ts < m_currentTs)
        {
            MtpInterface::g_xlpPastClamps.fetch_add(1, std::memory_order_relaxed);
            // STRICT-FORWARD: clamp to m_currentTs + 1 tick, not m_currentTs.
            // Clamping to the exact current tick re-feeds the same-tick
            // ProcessOneRound while-loop (a clamped completion's handler can
            // schedule more events at m_currentTs) -> intermittent MT livelock.
            // +1 tick makes every clamped event advance time monotonically, so
            // with finite events the while(Next()<=grantedTime) loop must
            // terminate. Cost: <=1 ns per past-arrival (negligible).
            ev.key.m_ts = m_currentTs + 1;
        }
        ev.key.m_uid = m_uid++;
        m_events->Insert(ev);
        m_pendingEventCount++;
    };

    for (auto& queue : m_mailbox) // in order of sender system ID
    {
        if (queue.empty())
        {
            continue;
        }
        // The events of one sender are delivered in increasing order of (sender time,
        // sender ID, sender uid counter, event key). A sender appends them in its own
        // processing order, so the queue is usually already strictly increasing: a
        // device schedules its TransmitComplete locally (uid counter + 1) before the
        // channel sends the packet. Then sorting it in decreasing order and popping
        // from the back would visit the entries in their stored order, and since no
        // two entries are equivalent that order is the only sorted one: walking the
        // queue forward gives the same uids. Otherwise (ties or disorder) sort and
        // pop exactly as before.
        bool increasing = true;
        for (size_t k = 1; increasing && k < queue.size(); ++k)
        {
            increasing = queue[k - 1] < queue[k];
        }
        if (increasing)
        {
            for (auto& evWithTs : queue)
            {
                deliver(std::get<3>(evWithTs));
            }
            queue.clear();
        }
        else
        {
            std::sort(queue.begin(), queue.end(), std::greater<>());
            while (!queue.empty())
            {
                deliver(std::get<3>(queue.back()));
                queue.pop_back();
            }
        }
    }
}

void
LogicalProcess::ProcessOneRound()
{
    NS_LOG_FUNCTION(this);

    // set thread context
    MtpInterface::SetSystem(m_systemId);

    // calculate time window
    Time grantedTime =
        Min(MtpInterface::GetSmallestTime() + m_lookAhead, MtpInterface::GetNextPublicTime());

    auto start = std::chrono::steady_clock::now();

    // process events
    while (Next() <= grantedTime)
    {
        Scheduler::Event next = m_events->RemoveNext();
        m_eventCount++;
        NS_LOG_LOGIC("handle " << next.key.m_ts);

        m_currentTs = next.key.m_ts;
        m_currentContext = next.key.m_context;
        m_currentUid = next.key.m_uid;

        next.impl->Invoke();
        next.impl->Unref();
    }

    auto end = std::chrono::steady_clock::now();
    m_executionTime = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
}

EventId
LogicalProcess::Schedule(const Time& delay, EventImpl* event)
{
    Scheduler::Event ev;

    ev.impl = event;
    ev.key.m_ts = m_currentTs + delay.GetTimeStep();
    ev.key.m_context = GetContext();
    ev.key.m_uid = m_uid++;
    m_events->Insert(ev);

    return EventId(event, ev.key.m_ts, ev.key.m_context, ev.key.m_uid);
}

void
LogicalProcess::ScheduleAt(const uint32_t context, const Time& time, EventImpl* event)
{
    Scheduler::Event ev;

    ev.impl = event;
    ev.key.m_ts = time.GetTimeStep();
    ev.key.m_context = context;
    ev.key.m_uid = m_uid++;
    m_events->Insert(ev);
}

void
LogicalProcess::ScheduleWithContext(LogicalProcess* remote,
                                    const uint32_t context,
                                    const Time& delay,
                                    EventImpl* event)
{
    Scheduler::Event ev;

    ev.impl = event;
    ev.key.m_ts = delay.GetTimeStep() + m_currentTs;
    ev.key.m_context = context;

    if (remote == this)
    {
        ev.key.m_uid = m_uid++;
        m_events->Insert(ev);
    }
    else
    {
        ev.key.m_uid = EventId::UID::INVALID;
        remote->m_mailbox[m_systemId].emplace_back(m_currentTs, m_systemId, m_uid, ev);
    }
}

void
LogicalProcess::InvokeNow(const Scheduler::Event& ev)
{
    uint32_t oldSystemId = MtpInterface::GetSystem()->GetSystemId();
    MtpInterface::SetSystem(m_systemId);

    m_eventCount++;
    NS_LOG_LOGIC("handle " << ev.key.m_ts);

    m_currentTs = ev.key.m_ts;
    m_currentContext = ev.key.m_context;
    m_currentUid = ev.key.m_uid;

    ev.impl->Invoke();
    ev.impl->Unref();

    // restore previous thread context
    MtpInterface::SetSystem(oldSystemId);
}

void
LogicalProcess::Remove(const EventId& id)
{
    if (IsExpired(id))
    {
        return;
    }
    Scheduler::Event event;

    event.impl = id.PeekEventImpl();
    event.key.m_ts = id.GetTs();
    event.key.m_context = id.GetContext();
    event.key.m_uid = id.GetUid();
    m_events->Remove(event);
    event.impl->Cancel();
    // whenever we remove an event from the event list, we have to unref it.
    event.impl->Unref();
}

bool
LogicalProcess::IsExpired(const EventId& id) const
{
    return id.PeekEventImpl() == nullptr || id.GetTs() < m_currentTs ||
           (id.GetTs() == m_currentTs && id.GetUid() <= m_currentUid) ||
           id.PeekEventImpl()->IsCancelled();
}

void
LogicalProcess::SetScheduler(ObjectFactory schedulerFactory)
{
    Ptr<Scheduler> scheduler = schedulerFactory.Create<Scheduler>();
    if (m_events)
    {
        while (!m_events->IsEmpty())
        {
            Scheduler::Event next = m_events->RemoveNext();
            scheduler->Insert(next);
        }
    }
    m_events = scheduler;
}

Time
LogicalProcess::Next() const
{
    if (m_stop || m_events->IsEmpty())
    {
        return Time::Max();
    }
    else
    {
        Scheduler::Event ev = m_events->PeekNext();
        return TimeStep(ev.key.m_ts);
    }
}

} // namespace ns3
