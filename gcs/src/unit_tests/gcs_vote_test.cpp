// Copyright (C) 2026 Codership Oy <info@codership.com>

/*
 * Tests of gcs_vote() against a single node GCS connection on the dummy
 * backend.
 */

#include "../gcs.hpp"

#include <gu_dbug.h>
#include <gu_debug_sync.hpp>
#include <gu_conf.h>
#include <galerautils.h>
#include <GCache.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include "gcs_vote_test.hpp" // must be included last

namespace
{
    /* Single node connection on the dummy backend. A thread receives actions
     * from the connection the way the replicator does. */
    class Conn
    {
    public:
        /* With start_recv false no thread receives actions until
         * start_recv() is called. */
        explicit Conn(bool const start_recv_thd = true)
            : conf_(),
              cache_(NULL),
              gcs_(NULL),
              uuid_(),
              seqno_(GCS_SEQNO_ILL),
              ready_(false),
              recv_ret_(1),
              closed_(false),
              recv_thd_()
        {
            gu_config_t* const gconf(gu_config_create());
            ck_assert(gconf != NULL);
            gu::Config& conf(*reinterpret_cast<gu::Config*>(gconf));
            gcache::GCache::register_params(conf);
            gu_config_set_string(gconf, "gcache.size", "0");
            gu_config_set_string(gconf, "gcache.page_size", "1M");
            gcs_register_params(conf);
            conf_ = gconf;

            cache_ = gcache_create(gconf, "");
            ck_assert(cache_ != NULL);

            gcs_ = gcs_create(conf, cache_, NULL, NULL, NULL, 0, 0);
            ck_assert(gcs_ != NULL);

            long const err(gcs_open(gcs_, "vote_test", "dummy://", true));
            ck_assert_msg(0 == err, "gcs_open(): %ld (%s)", err,
                          strerror(-err));

            if (start_recv_thd) start_recv();
        }

        ~Conn()
        {
            /* gcs_close() once, so that the receive thread can be joined. */
            close();
            if (recv_thd_.joinable()) recv_thd_.join();
            gcs_destroy(gcs_);
            gcache_destroy(cache_);
            gu_config_destroy(conf_);
        }

        /* Polls pred every 10 ms for at most seconds. Returns pred(). */
        template <typename Pred>
        static bool wait_for(Pred pred, int seconds)
        {
            for (int i(0); i < seconds*100 && !pred(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return pred();
        }

        /* Waits until the connection is joined to the group. */
        void wait_ready()
        {
            ck_assert_msg(wait_for([this]() { return ready_.load(); }, 10),
                          "Connection did not become ready");
        }

        /* Waits until the receive thread exits. */
        bool wait_recv_exit(int seconds)
        {
            return wait_for([this]() { return recv_ret_ <= 0; }, seconds);
        }

        /* Starts the thread that receives actions. */
        void start_recv()
        {
            recv_ret_ = 1;
            recv_thd_ = std::thread(&Conn::recv_loop, this);
        }

        /* Closes the connection once, wakes up the receive thread. */
        void close()
        {
            if (!closed_.exchange(true)) gcs_close(gcs_);
        }

        /* False once the receive thread has left. */
        bool             recv_running() const { return recv_ret_ > 0; }

        gcs_conn_t*      gcs()   { return gcs_; }

        /* uuid_ and seqno_ are written by the receive thread on each
         * configuration change and are not synchronized. They may be read
         * only after wait_ready() has returned, while no further
         * configuration change is expected. */
        const gu::GTID   gtid(gcs_seqno_t const offset = 1) const
        {
            ck_assert_msg(ready_, "gtid() called before wait_ready()");
            return gu::GTID(uuid_, seqno_ + offset);
        }

    private:
        void handle_cchange(const gcs_action& act)
        {
            gcs_act_cchange const conf(act.buf, act.size);
            int const my_idx(act.seqno_g);

            if (my_idx < 0 || conf.memb.empty())
            {
                /* self-leave: no members, nothing to look up */
                gcs_resume_recv(gcs_);
                return;
            }

            uuid_  = conf.uuid;
            seqno_ = conf.seqno;

            if (conf.memb[my_idx].state_ == GCS_NODE_STATE_PRIM)
            {
                /* pretend that state transfer is done */
                gu_uuid_t ist_uuid = {{0, }};
                gcs_seqno_t seqno;
                int const err(gcs_request_state_transfer(
                                  gcs_, 0, &conf.seqno, sizeof(conf.seqno), "",
                                  gu::GTID(ist_uuid, GCS_SEQNO_ILL), seqno));
                ck_assert_msg(err >= 0, "gcs_request_state_transfer(): %d",
                              err);
                gcs_join(gcs_, gu::GTID(uuid_, seqno), 0);
            }
            else
            {
                ready_ = true;
            }

            gcs_resume_recv(gcs_);
        }

        /* Frees the action buffer: gcache for ordered actions and state
         * requests, malloc for the rest. */
        void release(const gcs_action& act)
        {
            if (NULL == act.buf) return;

            switch (act.type)
            {
            case GCS_ACT_WRITESET:
            case GCS_ACT_CCHANGE:
            case GCS_ACT_STATE_REQ:
                gcache_free(cache_, act.buf);
                break;
            default:
                ::free(const_cast<void*>(act.buf));
                break;
            }
        }

        void recv_loop()
        {
            long ret;
            gcs_action act;
            while (true)
            {
                while ((ret = gcs_recv(gcs_, &act)) == -ECANCELED)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }

                if (ret <= 0) break;

                switch (act.type)
                {
                case GCS_ACT_CCHANGE:
                    handle_cchange(act);
                    break;
                case GCS_ACT_JOIN:
                case GCS_ACT_SYNC:
                    ready_ = true;
                    break;
                case GCS_ACT_STATE_REQ:
                    gcs_join(gcs_, gu::GTID(uuid_, seqno_), 0);
                    break;
                default:
                    break;
                }

                release(act);
            }
            recv_ret_ = ret;
        }

        gu_config_t*       conf_;
        gcache_t*          cache_;
        gcs_conn_t*        gcs_;
        gu::UUID           uuid_;
        gcs_seqno_t        seqno_;
        std::atomic<bool>  ready_;
        std::atomic<long>  recv_ret_;
        std::atomic<bool>  closed_;
        std::thread        recv_thd_;
    };
}

/* The GCS receive thread exits on a core error while a thread waits in
 * gcs_vote() for the voting result. Nothing else handles the vote or the
 * self-leave, so the voter must be woken by the exiting receive thread. The
 * dbug point makes the receive thread exit as soon as it receives a message
 * while a voter waits, usually the voter's own vote. The dbug point exists
 * only in builds with GU_DBUG_ON. */
#ifdef GU_DBUG_ON
START_TEST(gcs_vote_recv_thread_exit)
{
    Conn conn;
    conn.wait_ready();

    GU_DBUG_PUSH("d,gcs_recv_exit_on_vote_wait");

    std::atomic<int> vote_ret(1);
    std::atomic<bool> voted(false);
    std::thread voter([&]()
    {
        vote_ret = gcs_vote(conn.gcs(), conn.gtid(), 1, "error", 5);
        voted = true;
    });

    /* Joins the voter even if an assert below fails. Closing the
     * connection wakes up a voter that is still waiting. */
    struct Joiner
    {
        std::thread& thd_; Conn& conn_;
        ~Joiner() { if (thd_.joinable()) { conn_.close(); thd_.join(); } }
    } joiner{voter, conn};

    bool const woken(Conn::wait_for([&]() { return voted.load(); }, 10));

    GU_DBUG_POP();

    ck_assert_msg(woken, "gcs_vote() was not woken up by the exiting "
                  "receive thread");
    voter.join();

    ck_assert_msg(conn.wait_recv_exit(5), "receive thread did not exit");
    ck_assert_msg(vote_ret == -EBADFD, "gcs_vote() returned %d, expected %d",
                  vote_ret.load(), -EBADFD);
}
END_TEST

/* Collects the log, so that a test can check that a dbug point ran. */
static std::mutex log_mtx;
static std::string log_buf;

static void
capture_log(int, const char* const msg)
{
    std::lock_guard<std::mutex> lock(log_mtx);
    log_buf += msg;
    log_buf += '\n';
}

static bool
logged(const char* const text)
{
    std::lock_guard<std::mutex> lock(log_mtx);
    return log_buf.find(text) != std::string::npos;
}

/* The voting result is stored and signalled, then an event that can follow it
 * is run before the voter wakes up: the wake-up of an exiting receive thread,
 * a configuration change to another group, or a second vote. The dbug point
 * runs the event while the receive thread still holds the vote lock after it
 * stored the result, so the voter cannot run in between. The voter must get
 * the result, not the effect of the later event. */
/* Sets the log callback while no thread of a connection runs, because the
 * callback is a plain global that the threads read. Declare it before Conn. */
struct LogCapture
{
    LogCapture()  { gu_conf_set_log_callback(capture_log); }
    ~LogCapture() { gu_conf_set_log_callback(NULL); }
};

static void
vote_result_kept(const char* const point)
{
    LogCapture log_capture;
    Conn conn;
    conn.wait_ready();
    gu::GTID const gtid(conn.gtid(0));

    GU_DBUG_PUSH(point);

    std::atomic<int> vote_ret(1);
    std::atomic<bool> voted(false);
    std::thread voter([&]()
    {
        vote_ret = gcs_vote(conn.gcs(), gtid, 1, "error", 5);
        voted = true;
    });

    /* Joins the voter even if an assert below fails. */
    struct Joiner
    {
        std::thread& thd_; Conn& conn_;
        ~Joiner() { if (thd_.joinable()) { conn_.close(); thd_.join(); } }
    } joiner{voter, conn};

    bool const done(Conn::wait_for([&]() { return voted.load(); }, 10));

    GU_DBUG_POP();

    ck_assert_msg(done, "gcs_vote() did not return");
    voter.join();
    ck_assert_msg(logged((std::string("dbug point ") + (point + 2) +
                          " ran").c_str()),
                  "dbug point %s did not run", point + 2);
    ck_assert_msg(vote_ret == 0, "gcs_vote() returned %d, expected 0 (the "
                  "vote of this node is the result)", vote_ret.load());
}

START_TEST(gcs_vote_result_before_recv_thread_exit)
{
    vote_result_kept("d,gcs_wake_voter_after_vote");
}
END_TEST

START_TEST(gcs_vote_result_before_group_change)
{
    vote_result_kept("d,gcs_group_change_after_vote");
}
END_TEST

START_TEST(gcs_vote_result_before_second_vote)
{
    vote_result_kept("d,gcs_second_vote_after_vote");
}
END_TEST

/* A voter passes the first connection state check, then the receive thread
 * exits on a core error, and only then does the voter take the vote lock. The
 * voter must fail at once with -EBADFD and not wait for an answer that nobody
 * gives. On the dummy backend the core refuses the vote after the exit as
 * well, so this test shows the result for the caller, not the state check
 * after the lock alone. The sync point holds the voter between the first
 * state check and the lock. The second dbug point makes the receive thread
 * exit on the next message, which the test sends. */
START_TEST(gcs_vote_after_recv_thread_exit)
{
    Conn conn;
    conn.wait_ready();
    gu::GTID const gtid(conn.gtid(0));

    GU_DBUG_PUSH("d,gcs_vote_before_lock,gcs_recv_exit_on_message");

    std::atomic<int> vote_ret(1);
    std::atomic<bool> voted(false);
    std::thread voter([&]()
    {
        vote_ret = gcs_vote(conn.gcs(), gtid, 1, "error", 5);
        voted = true;
    });

    bool const held(Conn::wait_for([]()
    {
        return gu_debug_sync_waiters().find("gcs_vote_before_lock") !=
            std::string::npos;
    }, 10));
    if (!held)
    {
        gu_debug_sync_signal("gcs_vote_before_lock");
        voter.join();
    }
    ck_assert_msg(held, "voter did not reach the sync point");

    /* Any message makes the receive thread exit. */
    long const err(gcs_set_last_applied(conn.gcs(), gtid));
    ck_assert_msg(err >= 0, "gcs_set_last_applied(): %ld (%s)", err,
                  strerror(-err));
    bool const exited(conn.wait_recv_exit(5));
    if (!exited)
    {
        gu_debug_sync_signal("gcs_vote_before_lock");
        conn.close();
        voter.join();
    }
    ck_assert_msg(exited, "receive thread did not exit");

    gu_debug_sync_signal("gcs_vote_before_lock");
    bool const done(Conn::wait_for([&]() { return voted.load(); }, 5));
    GU_DBUG_POP();

    /* A voter that still waits cannot be woken. Detach it, so that the
     * failure is reported. */
    if (!done) voter.detach();
    ck_assert_msg(done, "gcs_vote() did not return after the receive thread "
                  "exited");
    voter.join();
    ck_assert_msg(vote_ret == -EBADFD, "gcs_vote() returned %d, expected %d",
                  vote_ret.load(), -EBADFD);
}
END_TEST
#endif /* GU_DBUG_ON */

/* The connection is destroyed while its receive queue still holds actions that
 * no thread fetched. The destroy must drop them. Without that it waits for them
 * to be fetched and never returns, so the test ends by its timeout. */
START_TEST(gcs_destroy_drops_queued_actions)
{
    {
        Conn conn(false);
        /* gcs_close() right after gcs_open() can reach the connection's
         * receive thread before it has started, and that thread aborts. Let
         * it start. By then it has queued the first actions. */
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}
END_TEST

/* A connection that is closed and destroyed normally. The receive thread has
 * drained the receive queue by then, so this runs the destroy path and not
 * the clear of queued actions. */
START_TEST(gcs_vote_conn_destroy)
{
    Conn conn;
    conn.wait_ready();
    /* If the receive thread has left on an error, ~Conn() skips the destroy
     * this test is named for. */
    ck_assert_msg(conn.recv_running(), "receive thread exited early");
}
END_TEST

Suite *gcs_vote_suite(void)
{
    Suite *s  = suite_create("GCS vote");
    TCase *tc = tcase_create("gcs_vote");

    suite_add_tcase (s, tc);
    tcase_set_timeout(tc, 60);
#ifdef GU_DBUG_ON /* the tests need the dbug points */
    tcase_add_test  (tc, gcs_vote_recv_thread_exit);
    tcase_add_test  (tc, gcs_vote_result_before_recv_thread_exit);
    tcase_add_test  (tc, gcs_vote_result_before_group_change);
    tcase_add_test  (tc, gcs_vote_result_before_second_vote);
    tcase_add_test  (tc, gcs_vote_after_recv_thread_exit);
#endif
    tcase_add_test  (tc, gcs_vote_conn_destroy);
    tcase_add_test  (tc, gcs_destroy_drops_queued_actions);

    return s;
}
