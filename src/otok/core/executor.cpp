// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#include "otok/core/executor.hpp"

#include <algorithm>
#include <exception>
#include <set>
#include <string>

namespace otok {

namespace {

using namespace std::chrono_literals;

// The task running on this thread: its broker, its priority, whether it holds its job.
struct running_task
{
    job_broker* broker = nullptr;
    job_priority priority;
    bool holding = false;
    std::function<void(bool, std::string const&)> notice;   // on_job_wait
};

thread_local running_task* current_task = nullptr;

// Takes a job, however long it waits, telling that it does when one is not free at once.
void take_again(running_task& t)
{
    if (!t.broker->take(t.priority, 0ms)) {
        if (t.notice) t.notice(true, {});
        while (!t.broker->take(t.priority, 50ms)) {}
        if (t.notice) t.notice(false, {});
    }
    t.holding = true;
}

}

job_broker::job_broker(std::int64_t jobs, std::filesystem::path dir, bool ticking)
    : jobs_{std::max<std::int64_t>(jobs, 1)}, dir_{std::move(dir)}, free_{jobs_}
{
    if (!ticking) return;
    ticker_ = std::thread{[this] {
        std::unique_lock lock{m_};
        while (!changed_.wait_for(lock, 50ms, [this] { return stop_; })) {
            lock.unlock();
            tick();
            lock.lock();
        }
    }};
}

job_broker::~job_broker()
{
    {
        std::lock_guard lock{m_};
        stop_ = true;
    }
    changed_.notify_all();
    if (ticker_.joinable()) ticker_.join();
}

bool job_broker::waiter_first(job_priority p) const
{
    return std::ranges::none_of(waiting_, [&](waiter const* w) { return w->queues && w->priority.before(p); });
}

bool job_broker::reclaim_locked(job_priority p, std::int64_t n)
{
    if (free_ >= n) return true;
    std::vector<lease*> after;
    for (lease* l : leases_) {
        if (l->idle > 0 && p.before(l->priority_)) after.push_back(l);
    }
    // the last first
    std::ranges::sort(after, [](lease const* a, lease const* b) { return b->priority_.before(a->priority_); });
    for (lease* l : after) {
        while (free_ < n && l->idle > 0) {
            if (!l->server_.try_acquire(std::chrono::milliseconds{0})) {
                l->idle = 0;    // its clients took the rest
                l->took = true;
                break;
            }
            --l->idle;
            --l->given;
            ++free_;
            l->reclaimed = true;
        }
        if (free_ >= n) break;
    }
    return free_ >= n;
}

bool job_broker::wanted_before_locked(job_priority p) const
{
    return !waiter_first(p) || std::ranges::any_of(leases_, [&](lease const* l) { return l->wants && l->priority_.before(p); });
}

bool job_broker::wanted_before(job_priority p)
{
    std::lock_guard lock{m_};
    return wanted_before_locked(p);
}

bool job_broker::take(job_priority p, std::chrono::milliseconds timeout)
{
    std::unique_lock lock{m_};
    waiter const self{p};
    waiting_.push_back(&self);
    bool const got = changed_.wait_for(lock, timeout, [&] {
        // the first of the waiting tasks, and no slice before it using all its tokens; a job free, or unused in the
        // jobserver of a slice after it
        return waiter_first(p) && std::ranges::none_of(leases_, [&](lease const* l) { return l->wants && l->priority_.before(p); })
            && reclaim_locked(p, 1);
    });
    std::erase(waiting_, &self);
    if (got) --free_;
    lock.unlock();
    changed_.notify_all();  // the next waiting task may be first now
    return got;
}

void job_broker::give()
{
    {
        std::lock_guard lock{m_};
        ++free_;
    }
    changed_.notify_all();
}

std::uint64_t job_broker::next_order()
{
    std::lock_guard lock{m_};
    return ++orders_;
}

std::int64_t job_broker::free_jobs()
{
    std::lock_guard lock{m_};
    return free_;
}

result<std::unique_ptr<job_broker::lease>> job_broker::attach(job_priority p)
{
    std::string name;
    {
        std::lock_guard lock{m_};
        name = "jobserver-" + std::to_string(++names_);
    }
    // clients may run every job; the broker decides how many they get
    auto server = jobserver::create(jobs_, 0, dir_, name);
    if (!server) return std::unexpected{server.error()};
    std::unique_ptr<lease> l{new lease{*this, std::move(*server), p}};
    std::lock_guard lock{m_};
    leases_.push_back(l.get());
    return l;
}

void job_broker::detach(lease& l)
{
    {
        std::lock_guard lock{m_};
        // its clients are gone: whatever it was given is free again
        free_ += l.given;
        std::erase(leases_, &l);
    }
    changed_.notify_all();
}

job_broker::lease::~lease()
{
    broker_.detach(*this);
}

std::int64_t job_broker::lease::hold(std::int64_t most)
{
    // at least half the jobs with the task's own, or all it may run when fewer (docs/PLAN.md decision 123): a tool
    // that started with what was free at the moment kept it to its end, one job while the others ended
    std::int64_t const least = std::clamp<std::int64_t>((broker_.jobs_ + 1) / 2 - 1, 0, std::max<std::int64_t>(most, 0));
    std::function<void(bool, std::string const&)> told;
    std::unique_lock lock{broker_.m_};
    // the jobs unused in the jobservers of slices after it are taken at once; those of slices before it come with the
    // next look (lay_out_locked), which keeps them free for it
    auto const can_start = [&](std::int64_t lent) {
        return !broker_.wanted_before_locked(priority_) && broker_.reclaim_locked(priority_, least + lent);
    };
    if (least > 0 && !can_start(0)) {
        // the task's job goes to others meanwhile; nothing is kept for it, so the jobs that end go on to other tasks
        running_task* const t = current_task && current_task->broker == &broker_ && current_task->holding ? current_task : nullptr;
        std::int64_t lent = 0;
        if (t) {
            ++broker_.free_;
            t->holding = false;
            lent = 1;
        }
        lock.unlock();
        broker_.changed_.notify_all();
        if (t && t->notice) t->notice(true, {});
        lock.lock();
        // tasks after it may take the jobs meanwhile (decision 123): it does not queue them
        waiter const self{priority_, least + lent, false};
        broker_.waiting_.push_back(&self);
        broker_.changed_.wait(lock, [&] { return can_start(lent); });
        std::erase(broker_.waiting_, &self);
        if (t) {
            --broker_.free_;
            t->holding = true;
            told = t->notice;
        }
    }
    std::int64_t n = 0;
    while (n < most && (n < least || !broker_.wanted_before_locked(priority_)) && broker_.reclaim_locked(priority_, 1)) {
        --broker_.free_;
        ++n;
    }
    given += n;
    held += n;
    lock.unlock();
    if (told) told(false, {});   // outside the lock: the display asks for in_use()
    return n;
}

void job_broker::lease::put_back(std::int64_t n)
{
    {
        std::lock_guard lock{broker_.m_};
        broker_.free_ += n;
        given -= n;
        held -= n;
    }
    broker_.changed_.notify_all();
}

void job_broker::lease::set_running(bool now, bool with_clients)
{
    {
        std::lock_guard lock{broker_.m_};
        running = now;
        clients = now && with_clients;
        took = false;
        offered = false;
        if (now) {
            // the unused jobs in its jobserver before its tools start: ninja looks for them at its start, and then
            // only as a command of it ends (docs/PLAN.md decision 186)
            if (clients) broker_.lay_out_locked();
        } else {
            // its clients are gone: the tokens they gave back are free at once
            wants = false;
            reclaimed = false;
            while (server_.try_acquire(std::chrono::milliseconds{0})) {
                --given;
                ++broker_.free_;
            }
            idle = 0;
        }
    }
    broker_.changed_.notify_all();
}

std::int64_t job_broker::lease::in_use()
{
    std::lock_guard lock{broker_.m_};
    return given - idle;
}

void job_broker::lay_out_locked()
{
    // every unused token back: those lying in the jobservers, which their clients have not taken since the last look
    std::vector<std::int64_t> left(leases_.size());
    for (std::size_t i = 0; i < leases_.size(); ++i) {
        lease* const l = leases_[i];
        std::int64_t d = 0;
        while (l->server_.try_acquire(std::chrono::milliseconds{0})) ++d;
        l->given -= d;
        free_ += d;
        left[i] = d;
        // a client of the jobserver that took every token laid out for it wants more, as does one never offered any;
        // ninja takes them only as it starts an edge, so tokens it leaves are no sign that it will not want them. One
        // never taking any is a step without the jobserver's clients, such as CMake's configure, though MAKEFLAGS is
        // in its environment.
        bool const clients = l->running && l->clients && l->held == 0;
        if (d < l->idle) l->took = true;
        if (l->idle > 0) l->offered = true;
        l->wants = clients && d == 0 && !l->reclaimed && (l->took || !l->offered);
        l->reclaimed = false;
        l->idle = 0;
    }
    auto const lays = [](lease const* l) { return l->running && l->clients && l->held == 0; };
    auto const first = [](job_priority a, job_priority b) { return a.before(b); };

    // a job for each, in their order: the slices wanting more and the tasks and tools waiting for jobs, which keep theirs
    // free
    struct claim
    {
        job_priority priority;
        lease* to = nullptr;
        std::int64_t need = 0;
    };
    std::vector<claim> claims;
    for (lease* l : leases_) {
        if (l->wants) claims.push_back({l->priority_, l, 1});
    }
    for (waiter const* w : waiting_) claims.push_back({w->priority, nullptr, w->need});
    std::ranges::stable_sort(claims, first, &claim::priority);
    std::int64_t kept = 0;     // of free_, for the waiting
    auto const spare = [&] { return free_ - kept; };
    for (claim const& c : claims) {
        if (spare() <= 0) break;
        if (c.to) {
            ++c.to->idle;
            ++c.to->given;
            --free_;
        } else {
            kept += std::min(c.need, spare());
        }
    }
    // one kept in each other slice whose clients took tokens, for it to find as it starts its next edge
    std::vector<lease*> order;
    for (lease* l : leases_) {
        if (lays(l)) order.push_back(l);
    }
    std::ranges::stable_sort(order, first, &lease::priority_);
    for (lease* l : order) {
        if (spare() <= 0) break;
        if (l->wants || !l->took) continue;
        ++l->idle;
        ++l->given;
        --free_;
    }
    // the rest, a job at a time, to the slice with the fewest: of those that want more, or, when none does, of all; those
    // that want nothing get back what they left first
    bool const wanting = std::ranges::any_of(order, [](lease const* l) { return l->wants; });
    if (!wanting) {
        for (lease* l : order) {
            std::size_t const i = static_cast<std::size_t>(std::ranges::find(leases_, l) - leases_.begin());
            std::int64_t const back = std::min(left[i] - l->idle, spare());
            if (back <= 0) continue;
            l->idle += back;
            l->given += back;
            free_ -= back;
        }
    }
    while (spare() > 0) {
        lease* fewest = nullptr;
        for (lease* l : order) {   // in their order: the first of those with as many
            if (wanting && !l->wants) continue;
            if (!fewest || l->given < fewest->given) fewest = l;
        }
        if (!fewest) break;
        ++fewest->idle;
        ++fewest->given;
        --free_;
    }
    for (lease* l : leases_) {
        for (std::int64_t i = 0; i < l->idle; ++i) l->server_.release();
    }
}

void job_broker::tick()
{
    {
        std::lock_guard lock{m_};
        lay_out_locked();
    }
    changed_.notify_all();
}

lent_job::lent_job(std::string const& what)
{
    if (!current_task || !current_task->holding) return;
    current_task->broker->give();
    current_task->holding = false;
    lent_ = true;
    if (current_task->notice) current_task->notice(true, what);
}

lent_job::~lent_job()
{
    if (!lent_) return;
    if (current_task->notice) current_task->notice(false, {});
    take_again(*current_task);
}

void job_boundary()
{
    running_task* t = current_task;
    if (!t || !t->holding || !t->broker->wanted_before(t->priority)) return;
    t->broker->give();
    t->holding = false;
    take_again(*t);
}

void on_job_wait(std::function<void(bool waits, std::string const& what)> notice)
{
    if (current_task) current_task->notice = std::move(notice);
}

job_broker* current_broker() noexcept
{
    return current_task ? current_task->broker : nullptr;
}

job_priority current_priority() noexcept
{
    return current_task ? current_task->priority : job_priority{};
}

std::vector<error> run_tasks(std::span<executor_task const> tasks, job_broker& broker, std::size_t most)
{
    std::mutex m;
    std::condition_variable changed;
    std::vector<std::size_t> waiting(tasks.size());     // unfinished tasks each one needs
    std::vector<std::vector<std::size_t>> dependents(tasks.size());
    std::vector<job_priority> priority(tasks.size());
    std::vector<std::size_t> ready;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        waiting[i] = tasks[i].after.size();
        for (std::size_t a : tasks[i].after) dependents[a].push_back(i);
    }
    // the weight of a task: every task after it, however far
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        std::set<std::size_t> after;
        std::vector<std::size_t> next = dependents[i];
        while (!next.empty()) {
            std::size_t const d = next.back();
            next.pop_back();
            if (after.insert(d).second) next.insert(next.end(), dependents[d].begin(), dependents[d].end());
        }
        priority[i].weight = after.size();
    }
    // with `m` held
    auto const make_ready = [&](std::size_t i) {
        priority[i].order = broker.next_order();
        ready.push_back(i);
    };
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        if (waiting[i] == 0) make_ready(i);
    }
    std::size_t running = 0;
    bool failed = false;
    std::vector<error> errors;
    std::vector<std::thread> threads;

    // with `m` held
    auto const start = [&](std::size_t i) {
        std::erase(ready, i);
        std::size_t const now = ++running;
        threads.emplace_back([&, i, now] {
            running_task task{&broker, priority[i], true, {}};
            current_task = &task;
            result<void> r;
            try {
                r = tasks[i].run(now);
            } catch (std::exception const& e) {
                r = fail(e.what());
            }
            current_task = nullptr;
            {
                std::lock_guard lock{m};
                --running;
                if (!r) {
                    failed = true;
                    errors.push_back(r.error());
                } else {
                    for (std::size_t d : dependents[i]) {
                        if (--waiting[d] == 0) make_ready(d);
                    }
                }
                changed.notify_all();
            }
            // after the task is counted out, so that the next one cannot start before it seems to end
            if (task.holding) broker.give();
        });
    };

    std::unique_lock lock{m};
    for (;;) {
        if (failed || ready.empty() || running >= most) {
            if (running == 0) break;
            changed.wait(lock);
            continue;
        }
        std::size_t const first = *std::ranges::min_element(ready, [&](std::size_t a, std::size_t b) { return priority[a].before(priority[b]); });
        // a job, or a running task ending meanwhile
        lock.unlock();
        bool const got = broker.take(priority[first], 50ms);
        lock.lock();
        if (!got) continue;
        if (failed) {
            broker.give();
            continue;
        }
        start(first);
    }
    lock.unlock();
    for (std::thread& t : threads) t.join();
    return errors;
}

}
