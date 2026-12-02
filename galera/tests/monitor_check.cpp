/*
 * Copyright (C) 2026 MariaDB plc
 */

#include "../src/monitor.hpp"

#include <check.h>
#include <errno.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
    /* Lets the test thread wait for a thread blocked in Monitor::enter()
     * to reach the point where it is parked, without sleeping. The monitor
     * calls into the order object while holding its own mutex and the
     * parked thread releases that mutex only by waiting on a condition, so
     * once the test thread has seen the call it has been made, any monitor
     * call it makes next (which needs the same mutex) is serialized after
     * the other thread has gone to sleep. */
    class Probe
    {
    public:
        /* Called from TestOrder::condition(), i.e. by enter() right before
         * it waits for a slot in process_. */
        void condition_called() { bump(condition_calls_); }

        /* Called from TestOrder::seqno(). */
        void seqno_called() { bump(seqno_calls_); }

        void wait_condition_calls(int n) { wait(condition_calls_, n); }
        void wait_seqno_calls(int n)     { wait(seqno_calls_, n); }

    private:
        void bump(int& counter)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++counter;
            cond_.notify_all();
        }

        void wait(const int& counter, int n)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cond_.wait(lock, [&counter, n]() { return counter >= n; });
        }

        std::mutex              mutex_;
        std::condition_variable cond_;
        int                     condition_calls_{0};
        int                     seqno_calls_{0};
    };

    /* Minimal order class for Monitor<>: strictly in-order processing. */
    class TestOrder
    {
    public:
        TestOrder(wsrep_seqno_t seqno = -1, Probe* probe = nullptr)
            : seqno_(seqno)
            , probe_(probe)
            , cond_(std::make_shared<gu::Cond>(
                        gu::get_cond_key(gu::GU_COND_KEY_LOCAL_MONITOR)))
        { }

        wsrep_seqno_t seqno() const
        {
            if (probe_) probe_->seqno_called();
            return seqno_;
        }

        gu::Cond* cond() { return cond_.get(); }

        bool condition(wsrep_seqno_t last_entered, wsrep_seqno_t last_left)
            const
        {
            if (probe_) probe_->condition_called();
            return (last_left + 1 == seqno_);
        }

#ifdef GU_DBUG_ON
        void debug_sync(gu::Mutex&) { }
#endif /* GU_DBUG_ON */

    private:
        wsrep_seqno_t seqno_;
        Probe*        probe_;
        /* Shared between copies (the monitor keeps a debug copy of the
         * object), so that a waiter and its waker see the same condition. */
        std::shared_ptr<gu::Cond> cond_;
    };

    typedef galera::Monitor<TestOrder> TestMonitor;
}

/* Happy path: objects enter and leave in order. */
START_TEST(monitor_enter_leave)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    for (wsrep_seqno_t i(1); i <= 10; ++i)
    {
        TestOrder o(i);
        mon.enter(o);
        ck_assert(mon.entered(o));
        mon.leave(o);
    }

    ck_assert(mon.last_left() == 10);
}
END_TEST

/* Interrupting an object which is not waiting in the monitor is a no-op. */
START_TEST(monitor_interrupt_not_waiting)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 5);

    /* Already left the monitor, there is nothing to cancel. */
    TestOrder const left(5);
    ck_assert(mon.interrupt(left) == TestMonitor::I_NOT_WAITING);
}
END_TEST

/* A waiting object is canceled and wakes up with EINTR. */
START_TEST(monitor_interrupt_waiter)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    /* seqno 2 can not enter before seqno 1 has left, so it will wait. */
    Probe     probe;
    TestOrder waiter(2, &probe);
    bool      entered(false);
    bool      interrupted(false);

    std::thread t([&mon, &waiter, &entered, &interrupted]()
    {
        try
        {
            mon.enter(waiter);
            /* Not reached: interrupt() below cancels the wait, so
             * enter() is expected to throw EINTR. Record it and assert
             * in the test thread - check assertions are not safe to
             * call from a spawned thread. */
            entered = true;
            mon.leave(waiter);
        }
        catch (gu::Exception& e)
        {
            interrupted = (EINTR == e.get_errno());
        }
    });

    /* Wait until enter() has found that the object may not proceed yet
     * and is about to wait for its turn. Interrupting before that is
     * equally valid - the slot is then canceled pre-emptively - so this is
     * not a race, it only makes the test exercise the S_WAITING branch.
     * The monitor mutex is held while condition() is called, so
     * interrupt() below can only get in once enter() is actually waiting. */
    probe.wait_condition_calls(1);

    ck_assert(mon.interrupt(waiter) == TestMonitor::I_CANCELED);

    t.join();
    ck_assert_msg(!entered,
                  "enter() succeeded despite the wait being interrupted");
    ck_assert_msg(interrupted,
                  "interrupted waiter did not throw EINTR out of enter()");
}
END_TEST

/* MGL-301: an object whose seqno falls outside of the monitor process
 * window has no slot in process_ to be canceled in, but it must still be
 * addressable - the caller needs it aborted in order to make progress,
 * and that very progress is what draining the monitor up to this seqno
 * depends on. If the object has not reached pre_enter() yet, interrupt()
 * leaves a precancel marker for it to pick up when it gets there. */
START_TEST(monitor_interrupt_out_of_window_precancels)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);
    ck_assert(mon.last_left() == 0);

    /* The last seqno still inside the window is canceled in place. */
    TestOrder const inside(mon.size() - 1);
    ck_assert(mon.interrupt(inside) == TestMonitor::I_CANCELED);

    /* At the window boundary and beyond a marker is left instead. */
    TestOrder at_limit(mon.size());
    ck_assert(mon.interrupt(at_limit) == TestMonitor::I_CANCELED);

    /* A repeated interrupt finds the marker already in place. */
    ck_assert(mon.interrupt(at_limit) == TestMonitor::I_NOT_WAITING);

    TestOrder const beyond(mon.size() * 2);
    ck_assert(mon.interrupt(beyond) == TestMonitor::I_CANCELED);

    /* The marker is honored: enter() fails with EINTR straight away
     * rather than waiting for window space to free up. */
    bool interrupted(false);
    try
    {
        mon.enter(at_limit);
    }
    catch (gu::Exception& e)
    {
        interrupted = (EINTR == e.get_errno());
    }
    ck_assert_msg(interrupted,
                  "precanceled object did not throw EINTR out of enter()");
}
END_TEST

/* MGL-301: an object which can not claim a slot in process_ parks in the
 * monitor's overflow registry. interrupt() must find and cancel it there
 * just like it cancels an in-window waiter. */
START_TEST(monitor_interrupt_out_of_window_waiter)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    /* A full window ahead of the drain point: enter() can not take a
     * slot and has to wait in the overflow registry. */
    Probe     probe;
    TestOrder waiter(mon.size() + 1, &probe);
    bool      entered(false);
    bool      interrupted(false);

    std::thread t([&mon, &waiter, &entered, &interrupted]()
    {
        try
        {
            mon.enter(waiter);
            /* Not reached, see monitor_interrupt_waiter above. */
            entered = true;
            mon.leave(waiter);
        }
        catch (gu::Exception& e)
        {
            interrupted = (EINTR == e.get_errno());
        }
    });

    /* Wait for the thread to register and park. Interrupting before it
     * gets there is equally valid - the seqno is then precanceled and
     * enter() fails just the same - so this is not a race, it only makes
     * the test exercise the overflow registry branch.
     * enter() reads the seqno once before taking the monitor mutex and
     * pre_enter() once more under it, as its last access to the object
     * before it registers in the overflow map and waits. Hence the second
     * call means that interrupt() below can only get in once the thread
     * is parked. */
    probe.wait_seqno_calls(2);

    ck_assert(mon.interrupt(waiter) == TestMonitor::I_CANCELED);

    t.join();
    ck_assert_msg(!entered,
                  "enter() succeeded despite the wait being interrupted");
    ck_assert_msg(interrupted,
                  "interrupted waiter did not throw EINTR out of enter()");
}
END_TEST

/* MGL-301: process_ is a ring buffer, so an out-of-window seqno aliases
 * onto the slot of a live, in-window one. Canceling the former must not
 * touch the latter - this is what the overflow registry exists for. */
START_TEST(monitor_interrupt_out_of_window_spares_aliased_slot)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    /* seqno 1 is inside the window; a full window above it shares its
     * slot in process_. */
    TestOrder const live(1);
    TestOrder const aliased(mon.size() + 1);
    ck_assert(live.seqno() % mon.size() == aliased.seqno() % mon.size());

    ck_assert(mon.interrupt(aliased) == TestMonitor::I_CANCELED);

    /* The live object's slot is untouched: it still enters and leaves. */
    ck_assert(!mon.canceled(live));

    TestOrder enterer(1);
    mon.enter(enterer);
    ck_assert(mon.entered(enterer));
    mon.leave(enterer);
    ck_assert(mon.last_left() == 1);
}
END_TEST

/* The window is relative to the drain point, not to absolute seqno: the
 * same seqno goes through the overflow registry while it is out of the
 * window and through its process_ slot once the drain point covers it. */
START_TEST(monitor_interrupt_window_follows_drain_point)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder const target(mon.size());

    /* Out of the window: no slot is touched, a marker is left instead. */
    ck_assert(mon.interrupt(target) == TestMonitor::I_CANCELED);
    ck_assert(!mon.canceled(TestOrder(1)));

    /* Advance the drain point: the very same seqno is now inside the
     * window and is canceled in its slot. */
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 1);
    ck_assert(mon.last_left() == 1);
    ck_assert(mon.interrupt(target) == TestMonitor::I_CANCELED);
    ck_assert(mon.canceled(target));
}
END_TEST

/* Entries of the overflow registry are supposed to clean up after
 * themselves; purge_stale() is the safety net for the ones that did not.
 * It must only drop entries at or below the monitor's own drain point -
 * anything above it may still be in use. */
START_TEST(monitor_purge_stale)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder const target(mon.size());

    ck_assert(mon.interrupt(target) == TestMonitor::I_CANCELED);
    /* Marker is in place. */
    ck_assert(mon.interrupt(target) == TestMonitor::I_NOT_WAITING);

    mon.purge_stale();
    ck_assert(mon.interrupt(target) == TestMonitor::I_NOT_WAITING);
}
END_TEST

/* purge_stale() must never drop a live waiter: it is parked above the
 * drain point and still holds an iterator into the registry, which it
 * erases itself on wake-up. Dropping it here would both invalidate that
 * iterator and lose the interrupt() wake-up the waiter depends on. */
START_TEST(monitor_purge_stale_spares_live_waiter)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    Probe     probe;
    TestOrder waiter(mon.size() + 1, &probe);
    bool      entered(false);
    bool      interrupted(false);

    std::thread t([&mon, &waiter, &entered, &interrupted]()
    {
        try
        {
            mon.enter(waiter);
            /* Not reached, see monitor_interrupt_waiter above. */
            entered = true;
            mon.leave(waiter);
        }
        catch (gu::Exception& e)
        {
            interrupted = (EINTR == e.get_errno());
        }
    });

    /* Let the waiter park in the overflow registry (see
     * monitor_interrupt_out_of_window_waiter), then purge. */
    probe.wait_seqno_calls(2);
    mon.purge_stale();

    /* The waiter is still registered and still interruptible. */
    ck_assert(mon.interrupt(waiter) == TestMonitor::I_CANCELED);

    t.join();
    ck_assert_msg(!entered,
                  "enter() succeeded despite the wait being interrupted");
    ck_assert_msg(interrupted,
                  "waiter was lost by purge_stale(), no EINTR out of enter()");
}
END_TEST

/* MGL-301: self_cancel() of a seqno beyond the window must not block
 * waiting for the window to reach it - the caller may be holding locks
 * the threads ahead of it need. Instead the seqno is recorded and is
 * accounted for once the window gets there. */
START_TEST(monitor_self_cancel_out_of_window)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder far(mon.size());
    mon.self_cancel(far); /* must return immediately */

    /* Not an interruptible waiter. */
    ck_assert(mon.interrupt(far) == TestMonitor::I_NOT_WAITING);

    /* Everything ahead of it goes through; once the last of them
     * leaves, the self-canceled seqno is passed over too. */
    for (wsrep_seqno_t i(1); i < far.seqno(); ++i)
    {
        TestOrder o(i);
        mon.enter(o);
        mon.leave(o);
    }

    ck_assert(mon.last_left() == far.seqno());
    ck_assert(mon.interrupt(far) == TestMonitor::I_NOT_WAITING);
    mon.purge_stale(); /* nothing left to purge, must not assert */
}
END_TEST

/* interrupt() got to the seqno before self_cancel() did: the precancel
 * marker must not outlive the self_cancel(). */
START_TEST(monitor_self_cancel_after_precancel)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder far(mon.size());
    ck_assert(mon.interrupt(far) == TestMonitor::I_CANCELED);
    mon.self_cancel(far);

    for (wsrep_seqno_t i(1); i < far.seqno(); ++i)
    {
        TestOrder o(i);
        mon.enter(o);
        mon.leave(o);
    }

    ck_assert(mon.last_left() == far.seqno());
    mon.purge_stale();
}
END_TEST

/* MGL-301: moving the position past pending overflow entries (SST, IST,
 * CC) must drop them, otherwise they would be admitted into slots behind
 * the window. */
START_TEST(monitor_set_position_drops_covered_overflow)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder self_canceled(mon.size());
    TestOrder precanceled(mon.size() + 1);
    TestOrder beyond(3 * mon.size());
    mon.self_cancel(self_canceled);
    ck_assert(mon.interrupt(precanceled) == TestMonitor::I_CANCELED);
    mon.self_cancel(beyond);

    /* Position jumps over the first two but not the third. */
    mon.set_initial_position(WSREP_UUID_UNDEFINED, mon.size() + 1);
    ck_assert(mon.last_left() == mon.size() + 1);

    /* Nothing stale remains: purge_stale() would assert(0) on it. */
    mon.purge_stale();

    /* The covered entries are gone, so the seqnos are plain history. */
    TestOrder next(mon.size() + 2);
    mon.enter(next);
    mon.leave(next);
    ck_assert(mon.last_left() == mon.size() + 2);

    /* The entry above the position is still pending. */
    ck_assert(mon.interrupt(beyond) == TestMonitor::I_NOT_WAITING);
}
END_TEST

/* Forced reset restarts the numbering: everything pending is dropped. */
START_TEST(monitor_reset_drops_all_overflow)
{
    TestMonitor mon(gu::GU_MUTEX_KEY_LOCAL_MONITOR,
                    gu::GU_COND_KEY_LOCAL_MONITOR);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 0);

    TestOrder far(3 * mon.size());
    mon.self_cancel(far);
    ck_assert(mon.interrupt(TestOrder(4 * mon.size())) ==
              TestMonitor::I_CANCELED);

    mon.set_initial_position(WSREP_UUID_UNDEFINED, -1);
    mon.set_initial_position(WSREP_UUID_UNDEFINED, 5);

    /* Not found in the registry anymore: gets precanceled afresh. */
    ck_assert(mon.interrupt(TestOrder(4 * mon.size())) ==
              TestMonitor::I_CANCELED);
    mon.purge_stale();
}
END_TEST

Suite* monitor_suite()
{
    Suite* s = suite_create("monitor_suite");
    TCase* tc;

    tc = tcase_create("monitor_case");
    tcase_add_test(tc, monitor_enter_leave);
    tcase_add_test(tc, monitor_interrupt_not_waiting);
    tcase_add_test(tc, monitor_interrupt_waiter);
    tcase_add_test(tc, monitor_interrupt_out_of_window_precancels);
    tcase_add_test(tc, monitor_interrupt_out_of_window_waiter);
    tcase_add_test(tc, monitor_interrupt_out_of_window_spares_aliased_slot);
    tcase_add_test(tc, monitor_interrupt_window_follows_drain_point);
    tcase_add_test(tc, monitor_self_cancel_out_of_window);
    tcase_add_test(tc, monitor_self_cancel_after_precancel);
    tcase_add_test(tc, monitor_set_position_drops_covered_overflow);
    tcase_add_test(tc, monitor_reset_drops_all_overflow);
    tcase_add_test(tc, monitor_purge_stale);
    tcase_add_test(tc, monitor_purge_stale_spares_live_waiter);
    tcase_set_timeout(tc, 60);
    suite_add_tcase(s, tc);

    return s;
}
