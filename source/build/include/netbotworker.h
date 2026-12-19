// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <utility>

#ifdef NETBOT_BENCHMARK
# include "netbotbenchmark.h"
#endif

#ifdef _WIN32
# include "windows_inc.h"
# include <process.h>
#else
# include <pthread.h>
#endif

// The game thread owns this worker, publishes snapshots by value, and applies
// the returned decisions to the simulation.
template <typename Snapshot, typename Decisions>
class NetBotWorker
{
public:
    explicit NetBotWorker(Decisions (*decide)(const Snapshot&)) : m_decide(decide) {}
    ~NetBotWorker() { stop(); }

    // Keep at most one waiting snapshot so slow decisions cannot build a queue.
    bool submit(Snapshot snapshot)
    {
#ifdef NETBOT_BENCHMARK
        // Unpaced matches must never depend on when the OS schedules a worker.
        // Both policies publish their result for the following simulation tick.
        if (netbotbenchmark::active())
        {
            m_decisions = m_decide(snapshot);
            m_hasDecisions = true;
            return true;
        }
#endif
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_started && !start())
            return false;

        m_snapshot = std::move(snapshot);
        m_hasSnapshot = true;
        m_wake.notify_one();
        return true;
    }

    bool take(Decisions& decisions)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_hasDecisions)
            return false;

        decisions = std::move(m_decisions);
        m_hasDecisions = false;
        return true;
    }

    // Drop work started before a roster or level change.
    void reset()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_generation;
        m_hasSnapshot = false;
        m_hasDecisions = false;
        m_snapshot = Snapshot{};
        m_decisions = Decisions{};
    }

    void stop()
    {
#ifdef NETBOT_BENCHMARK
        if (netbotbenchmark::active())
        {
            reset();
            return;
        }
#endif
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_started)
                return;
            m_stopping = true;
            m_wake.notify_one();
        }

#ifdef _WIN32
        WaitForSingleObject(m_thread, INFINITE);
        CloseHandle(m_thread);
#else
        pthread_join(m_thread, nullptr);
#endif
        reset();
        m_started = false;
        m_stopping = false;
    }

private:
    void run()
    {
        for (;;)
        {
            Snapshot snapshot;
            uint64_t generation;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stopping || m_hasSnapshot; });
                if (m_stopping)
                    return;
                snapshot = std::move(m_snapshot);
                generation = m_generation;
                m_hasSnapshot = false;
            }

            Decisions decisions = m_decide(snapshot);
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_stopping && generation == m_generation)
            {
                m_decisions = std::move(decisions);
                m_hasDecisions = true;
            }
        }
    }

#ifdef _WIN32
    static unsigned __stdcall runThread(void* worker)
    {
        static_cast<NetBotWorker*>(worker)->run();
        return 0;
    }
#else
    static void* runThread(void* worker)
    {
        static_cast<NetBotWorker*>(worker)->run();
        return nullptr;
    }
#endif

    bool start()
    {
        // The games are built without exceptions. Native creation APIs let
        // the host continue if the OS cannot allocate a worker thread.
#ifdef _WIN32
        m_thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, runThread, this, 0, nullptr));
        m_started = m_thread != nullptr;
#else
        m_started = pthread_create(&m_thread, nullptr, runThread, this) == 0;
#endif
        return m_started;
    }

    Decisions (* const m_decide)(const Snapshot&);
    std::mutex m_mutex;
    std::condition_variable m_wake;
#ifdef _WIN32
    HANDLE m_thread = nullptr;
#else
    pthread_t m_thread{};
#endif
    Snapshot m_snapshot{};
    Decisions m_decisions{};
    uint64_t m_generation = 0;
    bool m_started = false;
    bool m_stopping = false;
    bool m_hasSnapshot = false;
    bool m_hasDecisions = false;
};
