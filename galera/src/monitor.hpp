//
// Copyright (C) 2010-2013 Codership Oy
//

#ifndef GALERA_MONITOR_HPP
#define GALERA_MONITOR_HPP

#include "trx_handle.hpp"
#include <gu_lock.hpp> // for gu::Mutex and gu::Cond
#include <gu_limits.h>
#include <gu_throw.hpp>
#include "gu_thread_keys.hpp"

#include <memory>
#include <vector>
#include <map>
#include <set>

namespace galera
{
    template <class C>
    class Monitor
    {
    private:

        struct Process
        {
            Process()
                : obj_(0)
                , cond_()
                , wait_cond_()
                , state_(S_IDLE)
#ifndef NDEBUG
                , dobj_()
#endif /* NDEBUG */
            { }

            const C* obj_;
            gu::Cond* cond_;
            std::shared_ptr<gu::Cond> wait_cond_;
            enum State
            {
                S_IDLE,     // Slot is free
                S_WAITING,  // Waiting to enter applying critical section
                S_CANCELED,
                S_APPLYING, // Applying
                S_FINISHED  // Finished
            } state_;
#ifndef NDEBUG
            C dobj_;
#endif /* NDEBUG */


            std::shared_ptr<gu::Cond> wait_cond(
                gu::Lock& lock __attribute__((unused)),
                gu::CondKey cond_key)
            {
                assert(lock.owns_lock());
                if (not wait_cond_)
                {
                    wait_cond_ = std::make_shared<gu::Cond>(
                        gu::get_cond_key(cond_key));
                }
                return wait_cond_;
            }

            void wake_up_waiters(gu::Lock& lock __attribute__((unused)))
            {
                assert(lock.owns_lock());
                if (wait_cond_)
                {
                    wait_cond_->broadcast();
                    wait_cond_.reset();
                }
            }
        private:

            // non-copyable
            Process(const Process& other);
            void operator=(const Process&);
        };

        // MGL-301: an entry that cannot yet claim a slot in the
        // fixed-size process_ window (obj.seqno() - last_left_ >=
        // process_size_). It is registered in overflow_ map so that it
        // remains addressable: either for the duration of its wait in
        // pre_enter() (so that interrupt() can find and cancel it), or,
        // if it was self-canceled, until the window reaches it and it can
        // be moved to its process_ slot (see admit_overflow()).
        struct Overflow
        {
            enum State
            {
                O_WAITING,  // thread is waiting in pre_enter()
                O_CANCELED, // waiter was interrupted
                O_FINISHED  // self-canceled, no thread is waiting
            };

            Overflow(State state) : state_(state) { }
            State state_;
        };

        typedef std::map<wsrep_seqno_t, Overflow> OverflowMap;

        static const ssize_t process_size_ = (1ULL << 16);
        static const size_t  process_mask_ = process_size_ - 1;
    public:

        Monitor(enum gu::MutexKey mutex_key, enum gu::CondKey cond_key)
            :
            mutex_(gu::get_mutex_key(mutex_key)),
            cond_key_(cond_key),
            cond_(gu::get_cond_key(cond_key)),
            uuid_(WSREP_UUID_UNDEFINED),
            last_entered_(-1),
            last_left_(-1),
            drain_seqno_(GU_LLONG_MAX),
            process_(new Process[process_size_]),
            entered_(0),
            oooe_(0),
            oool_(0),
            win_size_(0),
            waits_(0),
            overflow_(),
            precancel_()
        { }

        ~Monitor()
        {
            delete[] process_;
            if (entered_ > 0)
            {
                log_info << "mon: entered " << entered_
                         << " oooe fraction " << double(oooe_)/entered_
                         << " oool fraction " << double(oool_)/entered_;
            }
            else
            {
                log_info << "apply mon: entered 0";
            }
        }

        /*
         * For ordered CC events this had to be changed:
         * - it either resets position to -1 or
         * - merely advances it to seqno if current position is behind.
         * Assumes that monitor has been drained.
         */
        void set_initial_position(const wsrep_uuid_t& uuid,
                                  wsrep_seqno_t const seqno)
        {
            gu::Lock lock(mutex_);

            state_debug_print("set_initial_position", seqno);
            uuid_ = uuid;
            // When the monitor position is reset, either all the
            // waiters must have been drained or the thread which is
            // resetting the position must hold the monitor (CC from IST).
            // Exception is -1 which means that the monitor is being
            // forcifully reset.
            assert(seqno == -1 || last_entered_ == last_left_ ||
                   last_entered_ == seqno);
            if (last_entered_ == -1 || seqno == -1)
            {
                // first call or reset
                last_entered_ = last_left_ = seqno;
            }
            else
#if 1 // now
            {
                if (last_left_    < seqno)      last_left_    = seqno;
                if (last_entered_ < last_left_) last_entered_ = last_left_;
            }

            drop_covered_overflow(seqno == -1);

            // some drainers may wait for us here
            cond_.broadcast();
#else // before
            {
                // drain monitor up to seqno but don't reset last_entered_
                // or last_left_
                drain_common(seqno, lock);
                drain_seqno_ = GU_LLONG_MAX;
            }
#endif
            if (seqno != -1)
            {
                const size_t idx(indexof(seqno));
                process_[idx].wake_up_waiters(lock);
            }
        }

        void enter(C& obj)
        {
            const wsrep_seqno_t obj_seqno(obj.seqno());
            const size_t        idx(indexof(obj_seqno));
            gu::Lock            lock(mutex_);

            state_debug_print("enter", obj);
            assert(obj_seqno > last_left_);

            pre_enter(obj, lock);

            if (gu_likely(process_[idx].state_ != Process::S_CANCELED))
            {
                assert(process_[idx].state_ == Process::S_IDLE);

                process_[idx].state_ = Process::S_WAITING;
                process_[idx].obj_   = &obj;
#ifndef NDEBUG
                process_[idx].dobj_.~C();
                new (&process_[idx].dobj_) C(obj);
#endif /* NDEBUG */
#ifdef GU_DBUG_ON
                obj.debug_sync(mutex_);
#endif // GU_DBUG_ON
                while (may_enter(obj) == false &&
                       process_[idx].state_ == Process::S_WAITING)
                {
                    process_[idx].cond_ = obj.cond();
                    ++waits_;
                    lock.wait(*process_[idx].cond_);
                    process_[idx].cond_ = 0;
                }

                if (process_[idx].state_ != Process::S_CANCELED)
                {
                    assert(process_[idx].state_ == Process::S_WAITING ||
                           process_[idx].state_ == Process::S_APPLYING);

                    process_[idx].state_ = Process::S_APPLYING;

                    ++entered_;
                    oooe_     += ((last_left_ + 1) < obj_seqno);
                    win_size_ += (last_entered_ - last_left_);
                    return;
                }
            }

            assert(process_[idx].state_ == Process::S_CANCELED);
            process_[idx].state_ = Process::S_IDLE;

            state_debug_print("enter canceled", obj);
            gu_throw_error(EINTR);
        }

        bool entered(const C& obj) const
        {
            return state(obj) == Process::S_APPLYING;
        }

        bool finished(const C& obj) const
        {
            return state(obj) == Process::S_FINISHED;
        }

        bool canceled(const C& obj) const
        {
            return state(obj) == Process::S_CANCELED;
        }

        void leave(const C& obj)
        {
#ifndef NDEBUG
            size_t   idx(indexof(obj.seqno()));
#endif /* NDEBUG */
            gu::Lock lock(mutex_);
            state_debug_print("leave", obj);

            assert(process_[idx].state_ == Process::S_APPLYING ||
                   process_[idx].state_ == Process::S_CANCELED);

            assert(process_[indexof(last_left_)].state_ == Process::S_IDLE);

            post_leave(obj.seqno(), lock);
        }

        void self_cancel(C& obj)
        {
            wsrep_seqno_t const obj_seqno(obj.seqno());
            size_t   idx(indexof(obj_seqno));
            gu::Lock lock(mutex_);

            state_debug_print("self_cancel", obj);

            assert(obj_seqno > last_left_);

            if (obj_seqno - last_left_ >= process_size_)
            {
                /* MGL-301: the seqno is out of process_ space and waiting
                 * for the window to reach it may deadlock the caller (it
                 * may be holding locks the threads ahead of it need).
                 * Record it as finished in the overflow registry instead;
                 * admit_overflow() moves it to its slot when the window
                 * gets there. */
                precancel_.erase(obj_seqno); // interrupt() may have been
                                             // here first
                std::pair<typename OverflowMap::iterator, bool> const ins
                    (overflow_.insert(std::make_pair(
                        obj_seqno, Overflow(Overflow::O_FINISHED))));
                assert(ins.second);
                (void)ins;
                return;
            }

            assert(process_[idx].state_ == Process::S_IDLE ||
                   process_[idx].state_ == Process::S_CANCELED);

#ifndef NDEBUG
            process_[idx].dobj_.~C();
            new (&process_[idx].dobj_) C(obj);
#endif /* NDEBUG */

            if (obj_seqno > last_entered_) last_entered_ = obj_seqno;

            if (obj_seqno <= drain_seqno_)
            {
                post_leave(obj.seqno(), lock);
            }
            else
            {
                process_[idx].state_ = Process::S_FINISHED;
            }
        }

        enum interrupt_result
        {
            I_CANCELED,      /* the object's wait was canceled           */
            I_NOT_WAITING    /* the object was not in a cancelable state */
        };

        interrupt_result interrupt(const C& obj)
        {
            gu::Lock lock(mutex_);

            if (obj.seqno() - last_left_ >= process_size_)
            {
                /* The target has not been admitted into this monitor's
                 * fixed-size window yet. Consult the dynamic overflow
                 * registry: either the target is already waiting
                 * in pre_enter() and registered in overflow_, or it hasn't
                 * reached pre_enter() yet, in which case we leave a
                 * precancel marker for it to pick up as soon as it does.
                 * Either way the handle remains addressable. */
                typename OverflowMap::iterator i
                    (overflow_.find(obj.seqno()));

                if (i != overflow_.end())
                {
                    Overflow& ovf(i->second);

                    if (ovf.state_ == Overflow::O_WAITING)
                    {
                        ovf.state_ = Overflow::O_CANCELED;
                        // wakes every pre_enter() waiter; only the one
                        // whose ovf.state_ we just set will act on it
                        cond_.broadcast();
                        return I_CANCELED;
                    }

                    return I_NOT_WAITING;
                }

                if (precancel_.insert(obj.seqno()).second == false)
                {
                    return I_NOT_WAITING; // already precanceled earlier
                }

                return I_CANCELED;
            }

            size_t idx(indexof(obj.seqno()));

            state_debug_print("interrupt", obj);

            if ((process_[idx].state_ == Process::S_IDLE &&
                 obj.seqno()          >  last_left_ ) ||
                process_[idx].state_ == Process::S_WAITING )
            {
                process_[idx].state_ = Process::S_CANCELED;
                if (process_[idx].cond_)
                {
                    process_[idx].cond_->signal();
                }
                // since last_left + 1 cannot be <= S_WAITING we're not
                // modifying a window here. No broadcasting.
                return I_CANCELED;
            }
            else
            {
                log_debug << "interrupting " << obj.seqno()
                          << " state " << process_[idx].state_
                          << " le " << last_entered_
                          << " ll " << last_left_;
            }

            return I_NOT_WAITING;
        }

        wsrep_seqno_t last_left() const
        {
            gu::Lock lock(mutex_);
            return last_left_;
        }

        wsrep_seqno_t last_entered() const
        {
            gu::Lock lock(mutex_);
            return last_entered_;
        }

        void last_left_gtid(wsrep_gtid_t& gtid) const
        {
            gu::Lock lock(mutex_);
            gtid.uuid = uuid_;
            gtid.seqno = last_left_;
        }

        ssize_t       size()        const { return process_size_; }

        bool would_block (wsrep_seqno_t seqno) const
        {
            return (seqno - last_left_ >= process_size_ ||
                    seqno > drain_seqno_);
        }

        void drain(wsrep_seqno_t seqno)
        {
            gu::Lock lock(mutex_);

            state_debug_print("drain", seqno);

            while (drain_seqno_ != GU_LLONG_MAX)
            {
                lock.wait(cond_);
            }

            drain_common(seqno, lock);

            // there can be some stale canceled entries
            update_last_left(lock);

            drain_seqno_ = GU_LLONG_MAX;
            cond_.broadcast();
        }

        void wait(wsrep_seqno_t seqno)
        {
            gu::Lock lock(mutex_);
            while (last_left_ < seqno)
            {
                size_t idx(indexof(seqno));
                auto cond(process_[idx].wait_cond(lock, cond_key_));;
                lock.wait(*cond);
            }
        }

        void wait(gu::GTID& gtid, const gu::datetime::Date& wait_until)
        {
            gu::Lock lock(mutex_);
            if (gtid.uuid() != uuid_)
            {
                throw gu::NotFound();
            }
            while (last_left_ < gtid.seqno())
            {
                size_t idx(indexof(gtid.seqno()));
                auto cond(process_[idx].wait_cond(lock, cond_key_));;
                lock.wait(*cond, wait_until);
            }
        }

        void get_stats(double* oooe, double* oool, double* win_size,
                       long long* waits) const
        {
            gu::Lock lock(mutex_);

            if (entered_ > 0)
            {
                *oooe = (oooe_ > 0 ? double(oooe_)/entered_ : .0);
                *oool = (oool_ > 0 ? double(oool_)/entered_ : .0);
                *win_size = (win_size_ > 0 ? double(win_size_)/entered_ : .0);
            }
            else
            {
                *oooe = .0; *oool = .0; *win_size = .0;
            }
            *waits = waits_;
        }

        void flush_stats()
        {
            gu::Lock lock(mutex_);
            oooe_ = 0; oool_ = 0; win_size_ = 0; entered_ = 0; waits_ = 0;
        }

        /* MGL-301: diagnostic safety net for overflow_/precancel_. Both
         * are supposed to always self-erase via pre_enter() and
         * interrupt(); an entry at or below the drain point is provably
         * stale, because an entry is only ever created for a seqno that
         * would_block(), which puts it strictly above last_left_.
         *
         * Intended to be called at a low, periodic cadence -- not on every
         * leave()/update_last_left(). */
        void purge_stale()
        {
            gu::Lock lock(mutex_);

            for (typename OverflowMap::iterator i(overflow_.begin());
                 i != overflow_.end();)
            {
                if (i->first <= last_left_)
                {
                    log_warn << "purging stale monitor overflow entry "
                             << "at seqno " << i->first;
                    assert(0);
                    overflow_.erase(i++);
                }
                else
                {
                    ++i;
                }
            }

            for (std::set<wsrep_seqno_t>::iterator i(precancel_.begin());
                 i != precancel_.end();)
            {
                if (*i <= last_left_)
                {
                    log_warn << "purging stale monitor precancel entry "
                             << "at seqno " << *i;
                    assert(0);
                    precancel_.erase(i++);
                }
                else
                {
                    ++i;
                }
            }
        }

    private:

        template <typename T>
        void state_debug_print(const std::string& method, const T& x)
        {
// #define GALERA_MONITOR_DEBUG_PRINT
#ifdef GALERA_MONITOR_DEBUG_PRINT
            log_info << typeid(C).name() << ": " << method << "(" << x
                     << "): le " << last_entered_ << ", ll " << last_left_;
#endif /* GALERA_MONITOR_DEBUG_PRINT */
        }

        size_t indexof(wsrep_seqno_t seqno) const
        {
            return (seqno & process_mask_);
        }

        bool may_enter(const C& obj) const
        {
            return obj.condition(last_entered_, last_left_);
        }

        // wait until it is possible to grab slot in monitor,
        // update last entered
        void pre_enter(C& obj, gu::Lock& lock)
        {
            assert(last_left_ <= last_entered_);

            const wsrep_seqno_t obj_seqno(obj.seqno());

            if (precancel_.erase(obj_seqno))
            {
                /* interrupt() already decided to cancel us before we
                 * got a chance to register in overflow_ below. Treat
                 * it exactly like being canceled while waiting. */
                gu_throw_error(EINTR);
            }

            if (would_block(obj_seqno))
            {
                /* obj_seqno is further ahead of last_left_ than
                 * process_ can represent. Register in the dynamic
                 * overflow map so interrupt() can still find and
                 * cancel us (MGL-301) */
                std::pair<typename OverflowMap::iterator, bool> const ins
                    (overflow_.insert(std::make_pair(
                        obj_seqno, Overflow(Overflow::O_WAITING))));
                assert(ins.second);
                Overflow& ovf(ins.first->second);

                while (would_block(obj_seqno) &&
                       ovf.state_ == Overflow::O_WAITING)
                {
                    lock.wait(cond_);
                }

                bool const canceled(ovf.state_ == Overflow::O_CANCELED);
                overflow_.erase(ins.first);

                if (canceled)
                {
                    gu_throw_error(EINTR);
                }
            }

            if (last_entered_ < obj_seqno) last_entered_ = obj_seqno;
        }

        /* MGL-301: the position has been set by other means than the
         * monitor's own progress (SST, IST, CC), so overflow entries it
         * covers are redundant. Drop them: leaving them behind would let
         * admit_overflow() write to a slot behind the window.
         *
         * Only entries nobody waits on are dropped. A thread parked in
         * pre_enter() erases its entry itself. It must not be at or below
         * the new position: all waiters are expected to have been drained
         * before the reset - asserted in debug builds, in release builds
         * it is canceled so that it fails with EINTR rather than entering
         * a slot behind the window. The caller's cond_ broadcast wakes it up.
         *
         * If 'reset' is true, the seqno numbering is restarted, so no
         * pending entry is meaningful anymore. */
        void drop_covered_overflow(bool const reset)
        {
            for (typename OverflowMap::iterator i(overflow_.begin());
                 i != overflow_.end();)
            {
                bool const covered(reset || i->first <= last_left_);

                if (covered && i->second.state_ == Overflow::O_FINISHED)
                {
                    overflow_.erase(i++);
                }
                else
                {
                    if (i->first <= last_left_)
                    {
                        log_warn << "monitor position set to " << last_left_
                                 << " under a waiter at seqno " << i->first;
                        assert(0);
                        i->second.state_ = Overflow::O_CANCELED;
                        // the caller must call cond_.broadcast() for this,
                        // set_initial_position() does that
                    }
                    ++i;
                }
            }

            for (std::set<wsrep_seqno_t>::iterator i(precancel_.begin());
                 i != precancel_.end();)
            {
                if (reset || *i <= last_left_) precancel_.erase(i++);
                else ++i;
            }
        }

        /* Move self-canceled overflow entries which the window has
         * reached to their process_ slots. */
        void admit_overflow()
        {
            for (typename OverflowMap::iterator i(overflow_.begin());
                 i != overflow_.end() &&
                     i->first - last_left_ < process_size_;)
            {
                if (i->second.state_ == Overflow::O_FINISHED &&
                    i->first > last_left_)
                {
                    Process& a(process_[indexof(i->first)]);
                    assert(a.state_ == Process::S_IDLE);
                    a.state_ = Process::S_FINISHED;
                    if (last_entered_ < i->first) last_entered_ = i->first;
                    overflow_.erase(i++);
                }
                else
                {
                    ++i;
                }
            }
        }

        void update_last_left(gu::Lock& lock)
        {
            bool moved;
            do
            {
                admit_overflow();
                moved = false;

                for (wsrep_seqno_t i = last_left_ + 1; i <= last_entered_;
                     ++i)
                {
                    Process& a(process_[indexof(i)]);

                    if (Process::S_FINISHED == a.state_)
                    {
                        a.state_   = Process::S_IDLE;
                        last_left_ = i;
                        moved      = true;
                        a.wake_up_waiters(lock);
                    }
                    else
                    {
                        break;
                    }
                }
            }
            while (moved && !overflow_.empty());

            assert(last_left_ <= last_entered_);
        }

        void wake_up_next()
        {
            for (wsrep_seqno_t i = last_left_ + 1; i <= last_entered_; ++i)
            {
                Process& a(process_[indexof(i)]);
                if (a.state_           == Process::S_WAITING &&
                    may_enter(*a.obj_) == true)
                {
                    // We need to set state to APPLYING here because if
                    // it is  the last_left_ + 1 and it gets canceled in
                    // the race  that follows exit from this function,
                    // there will be  nobody to clean up and advance
                    // last_left_.
                    a.state_ = Process::S_APPLYING;
                    if (a.cond_)
                    {
                        a.cond_->signal();
                    }
                }
            }
        }

        void post_leave(wsrep_seqno_t const obj_seqno, gu::Lock& lock)
        {
            const size_t idx(indexof(obj_seqno));

            if (last_left_ + 1 == obj_seqno) // we're shrinking window
            {
                process_[idx].state_ = Process::S_IDLE;
                last_left_           = obj_seqno;
                process_[idx].wake_up_waiters(lock);

                update_last_left(lock);
                oool_ += (last_left_ > obj_seqno);
                // wake up waiters that may remain above us (last_left_
                // now is max)
                wake_up_next();
            }
            else
            {
                process_[idx].state_ = Process::S_FINISHED;
            }

            process_[idx].obj_ = 0;

            assert((last_left_ >= obj_seqno &&
                    process_[idx].state_ == Process::S_IDLE) ||
                   process_[idx].state_ == Process::S_FINISHED);
            assert(last_left_ != last_entered_ ||
                   process_[indexof(last_left_)].state_ == Process::S_IDLE);

            if ((last_left_ >= obj_seqno) ||  // - occupied window shrinked
                (last_left_ >= drain_seqno_)) // - this is to notify drain that
                                              //   we reached drain_seqno_
            {
                cond_.broadcast();
            }
        }

        void drain_common(wsrep_seqno_t seqno, gu::Lock& lock)
        {
            log_debug << "draining up to " << seqno;

            drain_seqno_ = seqno;

            if (last_left_ > drain_seqno_)
            {
                log_warn << "last left " << last_left_
                         << " greater than drain seqno " << drain_seqno_;
#ifndef NDEBUG
                for (wsrep_seqno_t i = drain_seqno_; i <= last_left_; ++i)
                {
                    const Process& a(process_[indexof(i)]);
                    log_info << "applier " << i
                             << " in state " << a.state_;
                }
#endif
            }

            while (last_left_ < drain_seqno_) lock.wait(cond_);
        }

        typename Process::State state(const C& obj) const
        {
            const wsrep_seqno_t obj_seqno(obj.seqno());
            const size_t        idx(indexof(obj_seqno));
            gu::Lock lock(mutex_);
            while (would_block (obj_seqno))
            {
                lock.wait(cond_);
            }
            return process_[idx].state_;
        }

        Monitor(const Monitor&);
        void operator=(const Monitor&);

        mutable
        gu::Mutex mutex_;
        gu::CondKey cond_key_;
        gu::Cond  cond_;
        wsrep_uuid_t  uuid_;
        wsrep_seqno_t last_entered_;
        wsrep_seqno_t last_left_;
        wsrep_seqno_t drain_seqno_;
        Process*      process_;
        long entered_;  // entered
        long oooe_;     // out of order entered
        long oool_;     // out of order left
        long win_size_; // window between last_left_ and last_entered_
        // Total number of waits in the monitor. Incremented before
        // entering into waiting state.
        long long waits_;
        // MGL-301 dynamic overflow registry, guarded by mutex_ like
        // process_. See Overflow above and pre_enter()/interrupt().
        OverflowMap overflow_;
        // Seqnos BF-interrupted before pre_enter() had a chance to
        // register them in overflow_ (interrupt() raced ahead).
        std::set<wsrep_seqno_t> precancel_;
    };
}

#endif // GALERA_APPLY_MONITOR_HPP
