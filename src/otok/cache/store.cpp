// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#include "otok/cache/store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <thread>
#include <vector>

#include "otok/core/executor.hpp"
#include "otok/core/file_lock.hpp"
#include "otok/core/fs.hpp"
#include "otok/core/paths.hpp"
#include "otok/core/process.hpp"
#include "otok/core/sandbox.hpp"
#include "otok/core/sha256.hpp"
#include "otok/fetch/archive.hpp"
#include "otok/fetch/git.hpp"

namespace otok {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view cachedir_tag =
    "Signature: 8a477f597d28d172789f06886806bc55\n"
    "# This file is a cache directory tag created by otok.\n"
    "# For information about cache directory tags see https://bford.info/cachedir/\n";

// Names a layout-1 cache may contain at its top (cache.md 1).
bool is_layout_name(std::string const& name)
{
    static std::set<std::string, std::less<>> const names{
        "CACHEDIR.TAG", "layout", "downloads", "git", "index", "view", "sources", "builds", "dev", "projects", "failed", "tmp", "gc-stamp",
        "labels-cleared"};
    return names.contains(name) || name.ends_with(".lock") || name.ends_with(".tmp");
}

result<void> check_layout(fs::path const& root)
{
    std::error_code ec;
    fs::path const file = root / "layout";
    if (fs::exists(file, ec)) {
        auto text = read_file(file);
        if (!text) return std::unexpected{text.error()};
        int version = 0;
        if (std::sscanf(text->c_str(), "%d", &version) != 1 || version < 1) {
            return fail("'" + path_to_utf8(file) + "' is not a valid layout file");
        }
        if (version > cache_layout) {
            return fail("the cache '" + path_to_utf8(root) + "' has layout " + std::to_string(version) + ", which is newer than this otok knows ("
                + std::to_string(cache_layout) + "); use a newer otok, or another cache-dir");
        }
        return {};
    }
    for (fs::directory_entry const& e : fs::directory_iterator{root, ec}) {
        std::string const name = path_to_utf8(e.path().filename());
        if (!is_layout_name(name)) {
            return fail("'" + path_to_utf8(root) + "' is not empty and does not look like an otok cache (it contains '" + name
                + "'); set cache-dir to another directory");
        }
    }
    if (ec) return fail("cannot read '" + path_to_utf8(root) + "': " + ec.message());
    return write_file_atomic(file, std::to_string(cache_layout) + "\n");
}

// Windows, once per cache: the programs of slices built in the AppContainer by an earlier otok keep the Low label
// it left on them (docs/PLAN.md decision 181); cleared in every slice and dev slice, then `labels-cleared` is written.
// Best effort: what cannot be changed keeps its label, as before.
void clear_old_labels([[maybe_unused]] fs::path const& root, [[maybe_unused]] cache_notices const& notices)
{
#ifdef _WIN32
    std::error_code ec;
    fs::path const stamp = root / "labels-cleared";
    if (fs::exists(stamp, ec)) return;
    if (notices.fetching) notices.fetching("clearing the Low integrity label of the programs of the cache's slices, once (docs/PLAN.md decision 181)");
    // builds/<library>/<version>/slices/<key>/prefix and dev/<project>/<slice>/prefix
    auto const prefixes = [&](fs::path const& top, std::vector<std::string_view> const& inner, auto const& each) {
        std::vector<fs::path> level{top};
        for (std::string_view const step : inner) {
            std::vector<fs::path> next;
            for (fs::path const& dir : level) {
                if (!step.empty()) {
                    next.push_back(dir / step);
                    continue;
                }
                for (auto const& e : fs::directory_iterator{long_path(dir), ec})
                    if (e.is_directory(ec)) next.push_back(dir / e.path().filename());
                ec.clear();
            }
            level = std::move(next);
        }
        for (fs::path const& dir : level) each(dir / "prefix");
    };
    auto const clear = [](fs::path const& prefix) { (void)clear_low_labels(prefix); };
    prefixes(root / "builds", {"", "", "slices", ""}, clear);
    prefixes(root / "dev", {"", ""}, clear);
    (void)write_file_atomic(stamp, "");
#endif
}

std::string random_suffix()
{
    std::random_device rd;
    std::array<char, 9> hex;
    std::snprintf(hex.data(), hex.size(), "%08x", static_cast<unsigned>(rd()));
    return hex.data();
}

// The size of the files of a directory tree, or of a file.
result<std::uintmax_t> tree_size(fs::path const& path)
{
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) return fs::file_size(path, ec);
    std::uintmax_t bytes = 0;
    for (auto it = fs::recursive_directory_iterator{long_path(path), ec}; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        if (it->is_regular_file(ec)) bytes += it->file_size(ec);
    }
    if (ec) return fail("cannot read '" + path_to_utf8(path) + "': " + ec.message());
    return bytes;
}

// Entries are marked used, and garbage collection is due, when their time is older than this (cache.md 9).
constexpr std::chrono::hours a_day{24};

// Whether a file was written within the last minute: a tmp directory or lock being made, whose process may not hold the
// lock yet (it creates the lock file, then locks it, then creates the directory), so not one to remove.
bool just_made(fs::path const& path)
{
    std::error_code ec;
    auto const written = fs::last_write_time(path, ec);
    return !ec && fs::file_time_type::clock::now() - written < std::chrono::minutes{1};
}

// Removes tmp directories of processes that no longer run (cache.md 7): their lock can be taken. Those made within the
// last minute are left: another otok process may be between creating its lock file and locking it, and removing the file
// would orphan its directory (the sessions of one process are directories inside its own, cache_store::session).
void remove_stale_tmp(fs::path const& tmp_root, std::string const& own)
{
    std::error_code ec;
    std::set<std::string> locked, dirs;
    for (fs::directory_entry const& e : fs::directory_iterator{tmp_root, ec}) {
        std::string const name = path_to_utf8(e.path().filename());
        if (name == own || name == own + ".lock") continue;
        if (name.ends_with(".lock")) {
            locked.insert(name.substr(0, name.size() - 5));
        } else {
            dirs.insert(name);
        }
    }
    for (std::string const& name : locked) {
        fs::path const lock_file = tmp_root / (name + ".lock");
        if (just_made(lock_file)) {
            dirs.erase(name);
            continue;
        }
        auto lock = file_lock::try_acquire(lock_file);
        if (!lock || !*lock) {
            dirs.erase(name);
            continue;  // still running
        }
        fs::remove_all(long_path(tmp_root / name), ec);
        (*lock)->release();
        fs::remove(lock_file, ec);
        dirs.erase(name);
    }
    // a directory without a lock: its process takes the lock before creating it, so it is gone
    for (std::string const& name : dirs) {
        if (!just_made(tmp_root / name)) fs::remove_all(long_path(tmp_root / name), ec);
    }
}

// The entry locks the threads of this process hold or wait for, one registry for a store and its sessions: a thread
// waiting for another thread of the process (the builds of otok publish) is told nothing, since "another otok process"
// would be wrong (docs/PLAN.md decision 145). A thread is counted from before it tries the lock until it releases it, so
// a lock found taken while another thread of the process is counted is that thread's, or one it waits for too.
struct held_locks
{
    std::mutex m;
    std::map<fs::path, std::size_t> users;  // lock file → threads holding it or waiting for it

    // with m held
    void leave(fs::path const& path)
    {
        auto const it = users.find(path);
        if (it != users.end() && --it->second == 0) users.erase(it);
    }
};

// An entry's lock held, counted in the registry while it is.
class held_entry
{
public:
    held_entry(std::shared_ptr<held_locks> registry, fs::path path, file_lock lock)
        : registry_{std::move(registry)}, path_{std::move(path)}, lock_{std::move(lock)}
    {
    }
    held_entry(held_entry&&) noexcept = default;
    held_entry& operator=(held_entry&&) = delete;
    ~held_entry() { release(); }

    void release() noexcept
    {
        if (!registry_) return;
        std::lock_guard lock{registry_->m};
        registry_->leave(path_);
        lock_->release();
        registry_.reset();
    }

private:
    std::shared_ptr<held_locks> registry_;
    fs::path path_;
    std::optional<file_lock> lock_;
};

// Takes the lock `lock_file`, waiting while another holds it; `on_wait` is told before waiting whether another thread of
// this process holds it or waits for it (then the holder is taken for one of this process: a thread of it waiting for
// another process makes the wait silent too, which is rare and costs only the notice).
result<held_entry> hold_entry(std::shared_ptr<held_locks> const& registry, fs::path const& lock_file, std::function<void(bool within)> const& on_wait)
{
    bool within = false;
    {
        std::lock_guard lock{registry->m};
        std::size_t const others = registry->users[lock_file]++;
        auto taken = file_lock::try_acquire(lock_file);
        if (!taken) {
            registry->leave(lock_file);
            return std::unexpected{taken.error()};
        }
        if (*taken) return held_entry{registry, lock_file, std::move(**taken)};
        within = others > 0;
    }
    if (on_wait) on_wait(within);
    auto taken = file_lock::acquire(lock_file);
    if (!taken) {
        std::lock_guard lock{registry->m};
        registry->leave(lock_file);
        return std::unexpected{taken.error()};
    }
    return held_entry{registry, lock_file, std::move(*taken)};
}

}

namespace {

// The key of a git commit in the stores (cache.md 12.5): ac/<the SHA-256 of "git-commit:<commit>">.
std::string commit_key(std::string const& commit)
{
    return sha256_hex("git-commit:" + commit);
}

// The one pack in the objects of the bare repository `repo`.
result<fs::path> only_pack(fs::path const& repo)
{
    std::vector<fs::path> packs;
    std::error_code ec;
    for (fs::directory_entry const& e : fs::directory_iterator{repo / "objects" / "pack", ec}) {
        if (e.path().extension() == ".pack") packs.push_back(e.path());
    }
    if (packs.size() != 1) return fail("the fetch of the commit gave " + std::to_string(packs.size()) + " packs, not one");
    return packs.front();
}

// The pack of `commit` alone (its tree, no history) of the repository `repo`, which names it refs/otok/<commit>: fetched with
// depth 1 into a new bare repository `work`, whose pack it is (cache.md 12.5). `work` is the caller's to remove.
result<fs::path> make_commit_pack(git_tool const& git, fs::path const& repo, std::string const& commit, fs::path const& work, fs::path const& log)
{
    std::error_code ec;
    fs::remove_all(long_path(work), ec);
    fs::path const cwd = work.parent_path();
    if (auto ok = run_git(git, {"init", "--bare", "-q", path_to_utf8(work)}, cwd, log); !ok) return std::unexpected{ok.error()};
    // a pack kept as it came, however few its objects
    if (auto ok = run_git(git, {"--git-dir=" + path_to_utf8(work), "-c", "fetch.unpackLimit=1", "fetch", "-q", "--depth", "1", "--no-tags",
            path_to_utf8(repo), "+refs/otok/" + commit + ":refs/otok/" + commit}, cwd, log);
        !ok) {
        return std::unexpected{ok.error()};
    }
    return only_pack(work);
}

// The commit `commit` of the pack `pack` into the repository `repo` (cache.md 12.5): the pack indexed in a new bare repository
// `work`, which checks every object's hash, then the commit fetched from there with depth 1, which takes its objects alone.
result<void> take_commit_pack(git_tool const& git, fs::path const& pack, fs::path const& repo, std::string const& commit, fs::path const& work,
    fs::path const& log)
{
    std::error_code ec;
    fs::remove_all(long_path(work), ec);
    fs::path const cwd = work.parent_path();
    std::string const git_dir = "--git-dir=" + path_to_utf8(work);
    if (auto ok = run_git(git, {"init", "--bare", "-q", path_to_utf8(work)}, cwd, log); !ok) return std::unexpected{ok.error()};
    fs::path const stored = work / "objects" / "pack" / "pack-store.pack";
    fs::copy_file(long_path(pack), long_path(stored), ec);
    if (ec) return fail("cannot copy the pack: " + ec.message());
    if (auto ok = run_git(git, {git_dir, "index-pack", path_to_utf8(stored)}, cwd, log); !ok) return fail("the pack is damaged: " + ok.error().message);
    // its parents are not there: a shallow repository, as after a fetch with depth 1
    if (auto ok = write_file_atomic(work / "shallow", commit + "\n"); !ok) return ok;
    if (!run_git(git, {git_dir, "cat-file", "-e", commit + "^{commit}"}, cwd, log)) return fail("the pack does not hold the commit " + commit);
    if (auto ok = run_git(git, {git_dir, "update-ref", "refs/otok/commit", commit}, cwd, log); !ok) return std::unexpected{ok.error()};
    if (auto ok = run_git(git, {"--git-dir=" + path_to_utf8(repo), "fetch", "-q", "--depth", "1", "--no-tags", path_to_utf8(work),
            "+refs/otok/commit:refs/otok/" + commit}, cwd, log);
        !ok) {
        return std::unexpected{ok.error()};
    }
    return {};
}

// Uploads the pack of `commit` of `repo` to each of `to` that has none (cache.md 12.5): per store a line telling of it when this
// upload added it, nothing when one was there, or an error. `purpose` names what it was fetched for (a recipe), may be empty.
std::vector<result<std::string>> push_commit_pack(git_tool const& git, fs::path const& repo, std::string const& url, std::string const& commit,
    fs::path const& tmp, std::string const& pushed_by, std::vector<shared_store const*> const& to, std::string const& purpose = {})
{
    std::vector<result<std::string>> out;
    std::string const key = commit_key(commit);
    std::string const what = purpose.empty() ? url + " (" + commit + ")" : purpose + " (" + url + " " + commit + ")";
    fs::path const work = tmp / ("push-git-" + commit.substr(0, 16));
    fs::path const log = tmp / ("push-git-" + commit.substr(0, 16) + ".log");
    std::optional<fs::path> pack;
    std::optional<entry_descriptor> d;
    for (shared_store const* s : to) {
        // a pack there already: nothing made (packs of one commit may differ in their bytes; any of them is right)
        auto there = s->lookup(key);
        if (!there) {
            out.push_back(fail("cannot push " + what + ": " + there.error().message));
            continue;
        }
        if (*there) {
            out.push_back(std::string{});
            continue;
        }
        if (!pack) {
            auto made = make_commit_pack(git, repo, commit, work, log);
            if (!made) {
                out.push_back(fail("cannot push " + what + ": " + made.error().message));
                break;
            }
            auto hash = sha256_file(*made);
            std::error_code ec;
            std::uintmax_t const size = fs::file_size(long_path(*made), ec);
            if (!hash || ec) {
                out.push_back(fail("cannot push " + what + ": cannot read its pack"));
                break;
            }
            pack = *made;
            d = describe_push(archive_written{*hash, size}, pushed_by);
        }
        auto pushed = s->push(key, *pack, *d);
        if (!pushed) out.push_back(fail("cannot push " + what + ": " + pushed.error().message));
        else out.push_back(pushed->added ? "pushed " + what + " to '" + s->url() + "'" : std::string{});
    }
    std::error_code ec;
    fs::remove_all(long_path(work), ec);
    fs::remove(long_path(log), ec);
    return out;
}

}

struct cache_store::state
{
    fs::path root;
    fs::path tmp;
    // a session (cache_store::session): the store opened, whose locks and tmp directory it shares; its own tmp is a
    // directory in that one
    std::shared_ptr<state const> opened;
    std::filesystem::path builds;  // the tmp directory of the store opened, "build"
    std::optional<file_lock> use_lock;  // cache.lock, released last (declared before the others)
    std::optional<file_lock> tmp_lock;
    cache_notices notices;
    cache_access access = cache_access::shared;
    bool offline = false;
    fetch_locations mirrors;
    std::shared_ptr<held_locks> locks = std::make_shared<held_locks>();  // shared with the sessions

    void waiting(std::string const& what) const
    {
        if (notices.waiting) notices.waiting("waiting for another otok process: " + what);
    }

    // An entry's lock; the notice of waiting `what` only for another process's holding. A build waiting with `lend` lends its
    // job meanwhile (docs/PLAN.md decision 60).
    result<held_entry> hold(fs::path const& lock_file, std::string const& what, entry_wait* waited = nullptr, bool lend = false) const
    {
        std::optional<lent_job> lent;
        return hold_entry(locks, lock_file, [&](bool within) {
            if (waited) *waited = within ? entry_wait::this_process : entry_wait::other_process;
            if (!within) waiting(what);
            if (lend) lent.emplace("another build");
        });
    }

    void fetching(std::string const& what) const
    {
        if (notices.fetching) notices.fetching(what);
    }

    void warn(std::string const& what) const
    {
        if (notices.warning) notices.warning(what);
    }

    // the stores of the build cache holding input archives (cache.md 12.5), and the uploads to them under way
    std::vector<source_store> source_stores;
    std::mutex uploads_mutex;
    std::vector<std::thread> uploads;
    upload_report uploaded;

    // Uploads downloads/sha256/<sha256>, the download of `url`, to the stores that take it, in a thread of its own.
    void upload(std::string const& sha256, std::string const& url, fs::path const& file)
    {
        std::vector<shared_store const*> to;
        for (source_store const& s : source_stores) {
            if (s.push && (!url.starts_with("file:") || s.push_local)) to.push_back(&s.store);
        }
        if (to.empty()) return;
        std::lock_guard lock{uploads_mutex};
        uploads.emplace_back([this, sha256, url, file, to] {
            for (shared_store const* s : to) {
                auto added = s->put_file(sha256, file, tmp, pushed_by);
                std::lock_guard done{uploads_mutex};
                if (!added) uploaded.warnings.push_back("cannot push " + url + ": " + added.error().message);
                else if (*added) uploaded.pushed.push_back("pushed " + url + " to '" + s->url() + "'");
            }
        });
    }

    std::string pushed_by;  // the user named in the descriptors of the packs pushed (cache.md 12.1)

    // Uploads the pack of `commit` of the repository `repo`, fetched from `url` (refs/otok/<commit> naming it), to the stores
    // that take it, in a thread of its own (cache.md 12.5).
    void upload_commit(std::string const& url, std::string const& commit, fs::path const& repo, git_tool const& git, std::string const& purpose)
    {
        std::vector<shared_store const*> to;
        for (source_store const& s : source_stores) {
            if (s.push && (!is_local_git_url(url) || s.push_local)) to.push_back(&s.store);
        }
        if (to.empty()) return;
        std::lock_guard lock{uploads_mutex};
        uploads.emplace_back([this, url, commit, repo, git, to, purpose] {
            auto lines = push_commit_pack(git, repo, url, commit, tmp, pushed_by, to, purpose);
            std::lock_guard done{uploads_mutex};
            for (auto& line : lines) {
                if (!line) uploaded.warnings.push_back(line.error().message);
                else if (!line->empty()) uploaded.pushed.push_back(std::move(*line));
            }
        });
    }

    void join_uploads()
    {
        std::vector<std::thread> running;
        {
            std::lock_guard lock{uploads_mutex};
            running.swap(uploads);
        }
        for (std::thread& t : running) t.join();
    }

    ~state()
    {
        join_uploads();
        std::error_code ec;
        if (!tmp.empty()) fs::remove_all(long_path(tmp), ec);
        if (tmp_lock) {
            tmp_lock->release();
            fs::path lock_file = tmp;
            lock_file += ".lock";
            fs::remove(lock_file, ec);
        }
    }
};

cache_store::cache_store(std::unique_ptr<state> s) : state_{std::move(s)} {}

result<cache_store> cache_store::open(fs::path const& root, cache_notices notices, cache_access access)
{
    auto store = open_with(root, std::move(notices), access, true);
    if (!store) return std::unexpected{store.error()};
    return std::move(**store);
}

result<std::optional<cache_store>> cache_store::try_open_exclusive(fs::path const& root)
{
    return open_with(root, {}, cache_access::exclusive, false);
}

result<std::optional<cache_store>> cache_store::open_with(fs::path const& root, cache_notices notices, cache_access access, bool wait)
{
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) return fail("cannot create the cache '" + path_to_utf8(root) + "': " + ec.message());

    // otok processes share the cache; `otok clean` has it alone (cache.md 8)
    lock_mode const mode = access == cache_access::shared ? lock_mode::shared : lock_mode::exclusive;
    std::optional<file_lock> use;
    if (wait) {
        auto taken = file_lock::acquire(root / "cache.lock", [&] {
            if (!notices.waiting) return;
            notices.waiting(access == cache_access::shared ? "waiting for 'otok clean' to finish"
                                                           : "waiting for other otok processes to finish with the cache");
        }, mode);
        if (!taken) return std::unexpected{taken.error()};
        use = std::move(*taken);
    } else {
        auto taken = file_lock::try_acquire(root / "cache.lock", mode);
        if (!taken) return std::unexpected{taken.error()};
        if (!*taken) return std::optional<cache_store>{};
        use = std::move(**taken);
    }

    // Setting up the markers is serialized between processes.
    auto setup = file_lock::acquire(root / "layout.lock");
    if (!setup) return std::unexpected{setup.error()};
    if (auto ok = check_layout(root); !ok) return std::unexpected{ok.error()};
    if (!fs::exists(root / "CACHEDIR.TAG", ec)) {
        if (auto ok = write_file_atomic(root / "CACHEDIR.TAG", cachedir_tag); !ok) return std::unexpected{ok.error()};
    }
    clear_old_labels(root, notices);
    setup->release();

    auto s = std::make_unique<state>();
    s->root = root;
    s->notices = std::move(notices);
    s->access = access;
    s->use_lock = std::move(*use);
    fs::path const tmp_root = root / "tmp";
    fs::create_directories(tmp_root, ec);
    if (ec) return fail("cannot create '" + path_to_utf8(tmp_root) + "': " + ec.message());
    std::string const own = std::to_string(current_process_id()) + "-" + random_suffix();
    auto lock = file_lock::acquire(tmp_root / (own + ".lock"));
    if (!lock) return std::unexpected{lock.error()};
    s->tmp_lock = std::move(*lock);
    s->tmp = tmp_root / own;
    s->builds = s->tmp / "build";
    if (!fs::create_directory(s->tmp, ec)) return fail("cannot create '" + path_to_utf8(s->tmp) + "': " + ec.message());
    remove_stale_tmp(tmp_root, own);
    return std::optional<cache_store>{cache_store{std::move(s)}};
}

fs::path const& cache_store::root() const noexcept
{
    return state_->root;
}

fs::path const& cache_store::tmp() const noexcept
{
    return state_->tmp;
}

fs::path const& cache_store::builds() const noexcept
{
    return state_->builds;
}

result<cache_store> cache_store::session(cache_notices notices) const
{
    static std::atomic<unsigned> sessions{0};
    std::shared_ptr<state const> const opened = state_->opened ? state_->opened : state_;
    auto s = std::make_unique<state>();
    s->root = opened->root;
    s->access = opened->access;
    s->notices = std::move(notices);
    s->opened = opened;
    s->builds = opened->builds;
    s->locks = opened->locks;
    s->tmp = opened->tmp / ("session-" + std::to_string(++sessions));
    std::error_code ec;
    fs::remove_all(long_path(s->tmp), ec);
    if (!fs::create_directory(s->tmp, ec)) return fail("cannot create '" + path_to_utf8(s->tmp) + "': " + ec.message());
    return cache_store{std::move(s)};
}

void cache_store::set_offline(bool offline) noexcept
{
    state_->offline = offline;
}

bool cache_store::offline() const noexcept
{
    return state_->offline;
}

void cache_store::set_mirrors(fetch_locations mirrors)
{
    state_->mirrors = std::move(mirrors);
}

void cache_store::set_source_stores(std::vector<source_store> stores, std::string pushed_by)
{
    state_->source_stores = std::move(stores);
    state_->pushed_by = std::move(pushed_by);
}

std::vector<result<std::string>> cache_store::push_commits(std::span<std::pair<std::string, std::string> const> commits, git_tool const& git,
    std::span<source_store const> to) const
{
    std::vector<result<std::string>> out;
    std::set<std::string> done;
    for (auto const& [url, commit] : commits) {
        if (!done.insert(commit).second) continue;
        fs::path const repo = state_->root / "git" / git_url_key(url);
        fs::path const log = state_->tmp / "push-git.log";
        if (!run_git(git, {"--git-dir=" + path_to_utf8(repo), "cat-file", "-e", commit + "^{commit}"}, state_->tmp, log)) continue;
        std::vector<shared_store const*> stores;
        for (source_store const& s : to) {
            if (s.push && (!is_local_git_url(url) || s.push_local)) stores.push_back(&s.store);
        }
        if (stores.empty()) continue;
        // the ref the pack is fetched by; the repository only gains it
        if (auto ok = run_git(git, {"--git-dir=" + path_to_utf8(repo), "update-ref", "refs/otok/" + commit, commit}, state_->tmp, log); !ok) {
            out.push_back(fail("cannot push " + url + " (" + commit + "): " + ok.error().message));
            continue;
        }
        for (auto& line : push_commit_pack(git, repo, url, commit, state_->tmp, state_->pushed_by, stores)) out.push_back(std::move(line));
    }
    return out;
}

upload_report cache_store::finish_uploads()
{
    state_->join_uploads();
    std::lock_guard lock{state_->uploads_mutex};
    upload_report out = std::move(state_->uploaded);
    state_->uploaded = {};
    return out;
}

std::vector<result<std::string>> cache_store::push_downloads(std::span<cache_download const> downloads, std::span<source_store const> to) const
{
    std::vector<result<std::string>> out;
    std::set<std::string> done;
    std::error_code ec;
    for (cache_download const& d : downloads) {
        if (!done.insert(d.sha256).second) continue;
        fs::path const path = download_path(d.sha256);
        if (!fs::exists(path, ec)) continue;
        for (source_store const& s : to) {
            if (!s.push || (d.url.starts_with("file:") && !s.push_local)) continue;
            auto added = s.store.put_file(d.sha256, path, state_->tmp, state_->pushed_by);
            if (!added) out.push_back(fail("cannot push " + d.url + ": " + added.error().message));
            else out.push_back(*added ? "pushed " + d.url + " to '" + s.store.url() + "'" : std::string{});
        }
    }
    return out;
}

fs::path cache_store::download_path(std::string const& sha256) const
{
    return state_->root / "downloads" / "sha256" / sha256;
}

result<fs::path> cache_store::ensure(fs::path const& entry, std::string const& description,
    std::function<result<void>(fs::path const& staging)> const& make, entry_wait* waited)
{
    std::error_code ec;
    if (waited) *waited = entry_wait::none;
    if (fs::exists(entry, ec)) {  // entries appear atomically and never change
        mark_used(entry);
        return entry;
    }
    fs::create_directories(entry.parent_path(), ec);
    if (ec) return fail("cannot create '" + path_to_utf8(entry.parent_path()) + "': " + ec.message());

    fs::path lock_file = entry;
    lock_file += ".lock";
    auto lock = state_->hold(lock_file, description, waited, true);
    if (!lock) return std::unexpected{lock.error()};
    if (fs::exists(entry, ec)) {  // created by the holder we waited for
        mark_used(entry);
        return entry;
    }

    fs::path const staging = state_->tmp / entry.filename();
    fs::remove_all(long_path(staging), ec);
    if (auto ok = make(staging); !ok) {
        fs::remove_all(long_path(staging), ec);
        return std::unexpected{ok.error()};
    }
    // its last use is now (cache.md 9), whatever time unpacking gave it (an archive's, a commit's)
    fs::last_write_time(staging, fs::file_time_type::clock::now(), ec);
    rename_path(staging, entry, ec);
    if (ec) {
        std::string const reason = ec.message();
        fs::remove_all(long_path(staging), ec);
        return fail("cannot move '" + path_to_utf8(staging) + "' to '" + path_to_utf8(entry) + "': " + reason);
    }
    return entry;
}

result<void> cache_store::discard(fs::path const& entry, std::string const& description, std::function<bool(fs::path const& entry)> const& damaged)
{
    fs::path lock_file = entry;
    lock_file += ".lock";
    auto lock = state_->hold(lock_file, description, nullptr, true);
    if (!lock) return std::unexpected{lock.error()};
    std::error_code ec;
    if (!fs::exists(entry, ec) || !damaged(entry)) return {};
    fs::path aside = state_->tmp / entry.filename();
    aside += "-damaged";
    fs::remove_all(long_path(aside), ec);
    rename_path(entry, aside, ec);
    if (ec) {
        return fail("the damaged cache entry '" + path_to_utf8(entry) + "' cannot be removed (" + ec.message()
            + "): remove it by hand, or run 'otok clean --builds'");
    }
    fs::remove_all(long_path(aside), ec);
    return {};
}

std::string cache_store::project_key(fs::path const& project_dir)
{
    return sha256_hex(path_to_utf8(identity_path(project_dir))).substr(0, 32);
}

result<file_lock> cache_store::hold_project(fs::path const& project_dir, bool exclusive)
{
    std::error_code ec;
    std::string const key = project_key(project_dir);
    fs::path const dir = state_->root / "projects";
    fs::create_directories(dir, ec);
    if (ec) return fail("cannot create '" + path_to_utf8(dir) + "': " + ec.message());
    fs::path const owner = dir / (key + ".owner");
    auto lock = file_lock::acquire(dir / (key + ".lock"), [&] {
        std::string holder = read_file(owner).value_or("");
        while (!holder.empty() && (holder.back() == '\n' || holder.back() == '\r')) holder.pop_back();
        state_->waiting("working in the project '" + path_to_utf8(project_dir) + "'" + (holder.empty() ? std::string{} : " (PID " + holder + ")"));
    }, exclusive ? lock_mode::exclusive : lock_mode::shared);
    if (!lock) return std::unexpected{lock.error()};
    // for whoever waits next; not needed to work
    (void)write_file_atomic(owner, std::to_string(current_process_id()) + "\n");
    return lock;
}

std::vector<result<fs::path>> cache_store::fetch(std::span<cache_download const> downloads, http_settings const& settings)
{
    std::vector<std::optional<result<fs::path>>> results(downloads.size());
    std::error_code ec;

    // Missing files, each once; their locks are taken in sorted order, so two processes fetching
    // overlapping sets cannot deadlock.
    std::map<std::string, std::vector<std::size_t>> missing;
    for (std::size_t i = 0; i < downloads.size(); ++i) {
        fs::path const path = download_path(downloads[i].sha256);
        if (fs::exists(path, ec)) {
            mark_used(path);
            results[i] = path;
        } else {
            missing[downloads[i].sha256].push_back(i);
        }
    }
    if (!missing.empty()) fs::create_directories(state_->root / "downloads" / "sha256", ec);

    // a location of a missing file: a URL, or a store of the build cache (cache.md 3.1, 12.5)
    struct location
    {
        std::string url;
        shared_store const* store = nullptr;
    };
    // a missing file being downloaded: its locations, the next to try, what went wrong
    struct pending
    {
        std::string sha256;
        std::vector<location> locations;
        std::size_t next = 0;
        std::vector<std::string> errors{};
    };
    std::vector<held_entry> locks;
    std::vector<pending> files;
    for (auto const& [sha256, indices] : missing) {
        fs::path const path = download_path(sha256);
        fs::path lock_file = path;
        lock_file += ".lock";
        cache_download const& d = downloads[indices.front()];
        if (state_->offline) {
            for (std::size_t i : indices) results[i] = fail(d.url + " is not in the cache (--offline)");
            continue;
        }
        // the stores between the machine's mirrors and the recipe's own locations; for an input of a recipe otok publish
        // publishes, unless every request of the file allows them, only those with `publish-sources`
        archive_location_levels levels = archive_locations_by_level(sha256, d.url, d.mirrors, state_->mirrors, d.library);
        bool const from_stores = std::ranges::all_of(indices, [&](std::size_t i) { return downloads[i].from_stores; });
        std::vector<location> locations;
        for (std::string& u : levels.mirrored) locations.push_back({std::move(u)});
        for (source_store const& s : state_->source_stores) {
            if (from_stores || s.publish) locations.push_back({{}, &s.store});
        }
        for (std::string& u : levels.own) locations.push_back({std::move(u)});
        if (locations.empty()) {
            for (std::size_t i : indices) results[i] = fail("no asset-mirror or url-rewrite covers " + d.url + ", and mirrors-only is set");
            continue;
        }
        auto lock = state_->hold(lock_file, "downloading " + d.url);
        if (!lock) {
            for (std::size_t i : indices) results[i] = std::unexpected{lock.error()};
            continue;
        }
        locks.push_back(std::move(*lock));
        if (fs::exists(path, ec)) {
            for (std::size_t i : indices) results[i] = path;
            continue;
        }
        files.push_back({sha256, std::move(locations)});
    }

    // rounds: every file not yet downloaded tries its next location, all files at once
    for (;;) {
        std::vector<download_request> requests;
        std::vector<pending*> requested;
        std::vector<pending*> asked;  // of stores, each in a thread of its own beside the downloads
        for (pending& f : files) {
            if (f.next >= f.locations.size()) continue;
            location const& l = f.locations[f.next++];
            if (l.store) {
                asked.push_back(&f);
                continue;
            }
            state_->fetching("downloading " + l.url);
            requests.push_back({l.url, state_->tmp / f.sha256, f.sha256});
            requested.push_back(&f);
        }
        if (requests.empty() && asked.empty()) break;
        std::vector<result<bool>> answers(asked.size());
        std::vector<std::thread> asking;
        for (std::size_t k = 0; k < asked.size(); ++k) {
            pending const& f = *asked[k];
            asking.emplace_back([&, k, store = f.locations[f.next - 1].store, file = state_->tmp / f.sha256, sha256 = f.sha256] {
                answers[k] = store->fetch_file(sha256, file);
            });
        }
        auto const fetched = requests.empty() ? std::vector<result<downloaded>>{} : download_all(requests, settings);
        for (std::thread& t : asking) t.join();

        // the file at `file` from the location just tried of `f`, or why not
        auto const settle = [&](pending& f, result<void> got, fs::path const& file) {
            std::vector<std::size_t> const& indices = missing.at(f.sha256);
            cache_download const& d = downloads[indices.front()];
            if (!got) {
                f.errors.push_back(got.error().message);
                if (f.next < f.locations.size()) return;
                std::string message = f.errors.front();
                if (f.errors.size() > 1) {
                    message = "no location of " + d.url + " gave the file:";
                    for (std::string const& e : f.errors) {
                        message += "\n  ";
                        for (char const c : e) message += c == '\n' ? std::string{"\n    "} : std::string{c};
                    }
                }
                for (std::size_t i : indices) results[i] = fail(message);
                return;
            }
            bool const from_store = f.locations[f.next - 1].store != nullptr;
            f.next = f.locations.size();  // done
            fs::path const path = download_path(f.sha256);
            rename_path(file, path, ec);
            if (ec) {
                result<fs::path> const failure = fail("cannot move the download of " + d.url + " into the cache: " + ec.message());
                for (std::size_t i : indices) results[i] = failure;
                fs::remove(file, ec);
                return;
            }
            for (std::size_t i : indices) results[i] = path;
            // checked against its hash: given to the stores that take inputs (cache.md 12.5)
            if (!from_store) state_->upload(f.sha256, d.url, path);
        };
        for (std::size_t k = 0; k < requests.size(); ++k) {
            settle(*requested[k], fetched[k] ? result<void>{} : result<void>{std::unexpected{fetched[k].error()}}, requests[k].file);
        }
        for (std::size_t k = 0; k < asked.size(); ++k) {
            pending& f = *asked[k];
            std::string const& store = f.locations[f.next - 1].store->url();
            result<void> got;
            if (!answers[k]) {
                state_->warn(answers[k].error().message);
                got = std::unexpected{answers[k].error()};
            } else if (!*answers[k]) {
                got = fail("the build cache '" + store + "' does not have it");
            } else {
                state_->fetching("taken " + downloads[missing.at(f.sha256).front()].url + " from the build cache '" + store + "'");
            }
            settle(f, std::move(got), state_->tmp / f.sha256);
        }
    }
    locks.clear();

    std::vector<result<fs::path>> out;
    out.reserve(results.size());
    for (auto& r : results) out.push_back(std::move(*r));
    return out;
}

result<std::string> cache_store::fetch_new(std::string const& url, http_settings const& settings)
{
    if (state_->offline) return fail(url + " is not in the cache (--offline)");
    std::error_code ec;
    fs::create_directories(state_->tmp, ec);
    fs::path file = state_->tmp / "new-download";
    for (int n = 1; fs::exists(file, ec); ++n) file = state_->tmp / ("new-download-" + std::to_string(n));
    state_->fetching("downloading " + url);
    auto got = download_file({url, file, ""}, settings);
    if (!got) return std::unexpected{got.error()};
    fs::path const path = download_path(got->sha256);
    fs::create_directories(path.parent_path(), ec);
    fs::path lock_file = path;
    lock_file += ".lock";
    auto lock = state_->hold(lock_file, "downloading " + url);
    if (!lock) {
        fs::remove(file, ec);
        return std::unexpected{lock.error()};
    }
    if (fs::exists(path, ec)) {
        fs::remove(file, ec);
        mark_used(path);
        return got->sha256;
    }
    rename_path(file, path, ec);
    if (ec) {
        fs::remove(file, ec);
        return fail("cannot move the download of " + url + " into the cache: " + ec.message());
    }
    return got->sha256;
}

result<std::vector<cleaned_directory>> cache_store::clean(cache_parts parts, bool dry_run)
{
    if (state_->access != cache_access::exclusive) return fail("cleaning needs the cache opened for exclusive access");
    bool const all = !parts.downloads && !parts.sources && !parts.builds;
    std::vector<std::string> names;
    if (all || parts.downloads) names.emplace_back("downloads");
    if (all || parts.sources) {
        names.emplace_back("git");
        names.emplace_back("index");  // the commits of git indexes last read (cache.md 10)
        names.emplace_back("view");   // the files of index views (cache.md 11)
        names.emplace_back("sources");
    }
    if (all || parts.builds) {
        names.emplace_back("builds");
        names.emplace_back("failed");  // kept work directories of failed builds (keep-build-dirs)
        names.emplace_back("dev");     // the work directories of dev slices (otok-dev-toml.md 4)
    }

    std::vector<cleaned_directory> cleaned;
    for (std::string const& name : names) {
        fs::path const dir = state_->root / name;
        std::error_code ec;
        if (!fs::exists(dir, ec)) continue;
        auto bytes = tree_size(dir);
        if (!bytes) return std::unexpected{bytes.error()};
        cleaned.push_back({name, *bytes});
        if (dry_run) continue;
        // out of the way first: an interrupted clean leaves the rest in tmp/, removed by the next otok
        fs::path const trash = state_->tmp / ("clean-" + name);
        rename_path(dir, trash, ec);
        if (ec) return fail("cannot move '" + path_to_utf8(dir) + "' out of the cache: " + ec.message());
        fs::remove_all(long_path(trash), ec);
        if (ec) return fail("cannot remove '" + path_to_utf8(trash) + "': " + ec.message());
    }
    return cleaned;
}

result<collected_garbage> cache_store::collect_garbage(cache_parts parts, std::int64_t days, bool dry_run)
{
    if (state_->access != cache_access::exclusive) return fail("garbage collection needs the cache opened for exclusive access");
    bool const all = !parts.downloads && !parts.sources && !parts.builds;
    fs::path const& root = state_->root;
    std::error_code ec;

    // the entries of cache.md 1 and the kept work directories, without their lock files
    std::vector<fs::path> entries;
    auto const children = [&](fs::path const& dir, bool directories_only) {
        std::vector<fs::path> found;
        for (fs::directory_entry const& e : fs::directory_iterator{dir, ec}) {
            if (e.path().extension() == ".lock" || (directories_only && !e.is_directory(ec))) continue;
            found.push_back(e.path());
        }
        ec.clear();  // a part that does not exist has nothing to collect
        return found;
    };
    auto const add = [&](std::vector<fs::path> const& found) { entries.insert(entries.end(), found.begin(), found.end()); };
    if (all || parts.downloads) add(children(root / "downloads" / "sha256", false));
    if (all || parts.sources) {
        add(children(root / "git", true));
        add(children(root / "sources", true));
    }
    std::vector<fs::path> build_dirs;  // removed when left empty, deepest first
    if (all || parts.builds) {
        for (fs::path const& library : children(root / "builds", true)) {
            for (fs::path const& version : children(library, true)) {
                for (char const* kind : {"slices", "sources", "packages"}) {
                    add(children(version / kind, true));
                    build_dirs.push_back(version / kind);
                }
                build_dirs.push_back(version);
            }
            build_dirs.push_back(library);
        }
        add(children(root / "failed", true));
        // the work directories of dev slices, aged by their last build (otok-dev-toml.md 4)
        for (fs::path const& project : children(root / "dev", true)) {
            add(children(project, true));
            build_dirs.push_back(project);
        }
    }

    auto const now = fs::file_time_type::clock::now();
    collected_garbage out;
    for (fs::path const& entry : entries) {
        auto const used = fs::last_write_time(entry, ec);
        if (ec) return fail("cannot read the time of '" + path_to_utf8(entry) + "': " + ec.message());
        if (days > 0 && now - used <= a_day * std::min<std::int64_t>(days, 100 * 365)) continue;
        auto bytes = tree_size(entry);
        if (!bytes) return std::unexpected{bytes.error()};
        ++out.entries;
        out.bytes += *bytes;
        if (dry_run) continue;
        // out of the way first, as clean does
        fs::path const trash = state_->tmp / ("gc-" + std::to_string(out.entries));
        rename_path(entry, trash, ec);
        if (ec) return fail("cannot move '" + path_to_utf8(entry) + "' out of the cache: " + ec.message());
        fs::remove_all(long_path(trash), ec);
        if (ec) return fail("cannot remove '" + path_to_utf8(trash) + "': " + ec.message());
        fs::path lock_file = entry;
        lock_file += ".lock";
        fs::remove(lock_file, ec);  // no other process can hold it: the cache is ours alone
    }
    if (dry_run) return out;
    for (fs::path const& dir : build_dirs) {
        if (fs::is_empty(dir, ec)) fs::remove(dir, ec);
    }
    if (auto ok = write_file_atomic(root / "gc-stamp", ""); !ok) return std::unexpected{ok.error()};
    return out;
}

void cache_store::mark_used(fs::path const& entry) const
{
    std::error_code ec;
    auto const now = fs::file_time_type::clock::now();
    auto const used = fs::last_write_time(entry, ec);
    if (ec || now - used < a_day) return;
    fs::last_write_time(entry, now, ec);  // a read-only cache is still usable
}

bool cache_store::garbage_collection_due(fs::path const& root)
{
    std::error_code ec;
    auto const last = fs::last_write_time(root / "gc-stamp", ec);
    return ec || fs::file_time_type::clock::now() - last >= a_day;
}

result<fs::path> cache_store::unpacked_archive(std::string const& sha256)
{
    fs::path const archive_file = download_path(sha256);
    return ensure(state_->root / "sources" / ("archive-" + sha256), "unpacking " + sha256,
        [&](fs::path const& staging) { return extract_archive(archive_file, staging); });
}

result<fs::path> cache_store::git_repository(std::string const& url, std::string const& commit, std::string const& tag,
    git_tool const& git, std::string const& library, bool from_stores, std::string const& purpose, bool shared)
{
    fs::path const repo = state_->root / "git" / git_url_key(url);
    fs::path const log = state_->tmp / "git.log";
    std::string const git_dir = "--git-dir=" + path_to_utf8(repo);
    std::string const offline_miss = "commit " + commit + " of " + url + " is not in the cache (--offline)";
    std::error_code ec;
    if (state_->offline && !fs::exists(repo, ec)) return fail(offline_miss);

    auto created = ensure(repo, "creating the repository of " + url, [&](fs::path const& staging) -> result<void> {
        if (auto ok = run_git(git, {"init", "--bare", "-q", path_to_utf8(staging)}, state_->tmp, log); !ok) return std::unexpected{ok.error()};
        // `git archive` takes these attributes over the tree's .gitattributes: the exported files are
        // the bytes of the git objects (recipe-hash.md 2), whatever the repository asks for.
        return write_file_atomic(staging / "info" / "attributes",
            "* -text -eol -filter -ident -working-tree-encoding -export-ignore -export-subst\n");
    });
    if (!created) return std::unexpected{created.error()};

    fs::path lock_file = repo;
    lock_file += ".lock";
    auto lock = state_->hold(lock_file, "fetching " + url);
    if (!lock) return std::unexpected{lock.error()};

    auto const present = [&] { return run_git(git, {git_dir, "cat-file", "-e", commit + "^{commit}"}, state_->tmp, log).has_value(); };
    if (present()) return repo;
    if (state_->offline) return fail(offline_miss);

    // the commit from one location of the repository
    auto const fetch_from = [&](std::string const& from) -> result<void> {
        std::string const at = from + " (" + (tag.empty() ? commit : tag) + ")";
        state_->fetching(purpose.empty() ? "fetching " + at : "fetching " + purpose + " from " + at);
        // The tag first (cache.md 4): every server serves its tags. A moved tag is an error; a deleted
        // one leaves the fetch by hash.
        if (!tag.empty()) {
            std::string const ref = "refs/otok/tags/" + tag;
            if (run_git(git, {git_dir, "fetch", "-q", "--depth", "1", "--no-tags", from, "+refs/tags/" + tag + ":" + ref}, state_->tmp, log)) {
                auto points = run_git(git, {git_dir, "rev-parse", ref + "^{commit}"}, state_->tmp, log, true);
                std::string target = points.value_or("");
                while (!target.empty() && (target.back() == '\n' || target.back() == '\r')) target.pop_back();
                if (target != commit) {
                    return fail("the tag '" + tag + "' of " + from + " points to " + target + ", not to " + commit
                        + "; it was moved upstream, or the recipe names the wrong commit");
                }
                if (present()) return {};
            }
        }
        // One commit by its hash; a server that refuses unadvertised commits gets a fetch of its
        // branches and tags instead. The ref keeps the commit from being pruned.
        auto fetched = run_git(git, {git_dir, "fetch", "-q", "--depth", "1", "--no-tags", from, "+" + commit + ":refs/otok/" + commit}, state_->tmp, log);
        if (!fetched || !present()) {
            auto all = run_git(git, {git_dir, "fetch", "-q", "--no-tags", from, "+refs/heads/*:refs/otok/heads/*", "+refs/tags/*:refs/otok/tags/*"},
                state_->tmp, log);
            if (!all) return fail("cannot fetch commit " + commit + " from " + from + ": " + (fetched ? all.error().message : fetched.error().message));
            if (!present()) return fail("the repository " + from + " has no commit " + commit);
        }
        return {};
    };
    // the commit from a store of the build cache (cache.md 12.5): its pack, whose objects git checks; false when it has none
    auto const take_from = [&](shared_store const& store) -> result<bool> {
        auto found = store.lookup(commit_key(commit));
        if (!found) return std::unexpected{found.error()};
        if (!*found) return false;
        fs::path const pack = state_->tmp / ("git-" + commit.substr(0, 16) + ".pack");
        fs::path const work = state_->tmp / ("git-" + commit.substr(0, 16));
        auto ok = store.download(**found, pack);
        if (ok) ok = take_commit_pack(git, pack, repo, commit, work, log);
        std::error_code removed;
        fs::remove(long_path(pack), removed);
        fs::remove_all(long_path(work), removed);
        if (!ok) return fail("the build cache '" + store.url() + "': the pack of commit " + commit + " of " + url + ": " + ok.error().message);
        if (!present()) return fail("the build cache '" + store.url() + "': its pack of " + url + " does not give commit " + commit);
        state_->fetching(purpose.empty() ? "taken " + url + " (" + commit + ") from the build cache '" + store.url() + "'"
                                         : "taken " + purpose + " from the build cache '" + store.url() + "' (" + url + " " + commit + ")");
        return true;
    };
    // the URLs rewritten, the stores, then the URL itself, as for archives (cache.md 3.1, 4)
    struct location
    {
        std::string url;
        shared_store const* store = nullptr;
    };
    git_location_levels levels = git_locations_by_level(url, state_->mirrors, library);
    std::vector<location> locations;
    for (std::string& u : levels.rewritten) locations.push_back({std::move(u)});
    for (source_store const& s : state_->source_stores) {
        if (shared && (from_stores || s.publish)) locations.push_back({{}, &s.store});
    }
    if (!levels.own.empty()) locations.push_back({std::move(levels.own)});
    if (locations.empty()) return fail("no url-rewrite covers " + url + ", and mirrors-only is set");
    std::vector<std::string> errors;
    for (location const& l : locations) {
        if (l.store) {
            auto taken = take_from(*l.store);
            if (taken && *taken) return repo;
            if (!taken) {
                state_->warn(taken.error().message);
                errors.push_back(taken.error().message);
            } else {
                errors.push_back("the build cache '" + l.store->url() + "' does not have it");
            }
            continue;
        }
        auto ok = fetch_from(l.url);
        if (ok) {
            // checked by its hash: given to the stores that take inputs, its ref naming it for the pack (cache.md 12.5)
            if (shared && std::ranges::any_of(state_->source_stores, &source_store::push)
                && run_git(git, {git_dir, "update-ref", "refs/otok/" + commit, commit}, state_->tmp, log)) {
                state_->upload_commit(url, commit, repo, git, purpose);
            }
            return repo;
        }
        errors.push_back(ok.error().message);
    }
    if (errors.size() == 1) return fail(errors.front());
    std::string message = "no location of " + url + " gave commit " + commit + ":";
    for (std::string const& e : errors) message += "\n  " + e;
    return fail(message);
}

result<fs::path> cache_store::git_tree(std::string const& url, std::string const& commit, std::string const& tag, bool submodules,
    git_tool const& git, std::string const& library, bool from_stores, bool shared)
{
    std::string const name = "git-" + commit + (submodules ? "-submodules" : "");
    return ensure(state_->root / "sources" / name, "exporting " + commit + " of " + url, [&](fs::path const& staging) -> result<void> {
        auto repo = git_repository(url, commit, tag, git, library, from_stores, {}, shared);
        if (!repo) return std::unexpected{repo.error()};
        fs::path const log = state_->tmp / "git.log";
        std::string const git_dir = "--git-dir=" + path_to_utf8(*repo);
        fs::path const tar = state_->tmp / (name + ".tar");
        if (auto ok = run_git(git, {git_dir, "archive", "--format=tar", "-o", path_to_utf8(tar), commit}, state_->tmp, log); !ok) {
            return std::unexpected{ok.error()};
        }
        auto extracted = extract_archive(tar, staging, top_level::keep);
        std::error_code ec;
        fs::remove(tar, ec);
        if (!extracted) return extracted;
        fs::create_directories(staging, ec);  // an empty tree gives an empty archive
        if (!submodules || !fs::exists(staging / ".gitmodules", ec)) return {};

        // submodule.<name>.path / .url from .gitmodules
        auto config = run_git(git, {"config", "-f", path_to_utf8(staging / ".gitmodules"), "--get-regexp", "^submodule\\..*\\.(path|url)$"},
            state_->tmp, log, true);
        if (!config) return std::unexpected{config.error()};
        std::map<std::string, std::pair<std::string, std::string>> modules;  // name → (path, url)
        std::size_t start = 0;
        for (std::size_t end; (end = config->find('\n', start)) != std::string::npos; start = end + 1) {
            std::string const line = config->substr(start, end - start);
            std::size_t const space = line.find(' ');
            std::size_t const dot = line.rfind('.', space);
            if (space == std::string::npos || dot == std::string::npos || dot < 10) continue;
            std::string const module = line.substr(10, dot - 10);  // after "submodule."
            std::string const key = line.substr(dot + 1, space - dot - 1);
            (key == "path" ? modules[module].first : modules[module].second) = line.substr(space + 1);
        }
        for (auto const& [module, location] : modules) {
            auto const& [path, sub_url] = location;
            if (path.empty() || sub_url.empty()) continue;
            if (classify_file_path(path) != file_path_kind::inside) return fail("submodule '" + module + "' has the invalid path '" + path + "'");
            // "160000 commit <sha>\t<path>": the commit the superproject records
            auto entry = run_git(git, {git_dir, "ls-tree", commit, "--", path}, state_->tmp, log, true);
            if (!entry) return std::unexpected{entry.error()};
            if (!entry->starts_with("160000 commit ")) continue;  // listed in .gitmodules but not a submodule here
            std::string const sub_commit = entry->substr(14, 40);
            auto subtree = git_tree(resolve_submodule_url(url, sub_url), sub_commit, {}, true, git, library, from_stores, shared);
            if (!subtree) return fail("submodule '" + module + "': " + subtree.error().message);
            fs::path const target = staging / path_from_utf8(path);
            fs::remove_all(long_path(target), ec);
            if (auto ok = copy_tree(*subtree, target); !ok) return ok;
        }
        return {};
    });
}

result<fs::path> cache_store::git_directory(std::string const& url, std::string const& commit, std::string const& tag,
    std::string const& path, git_tool const& git, std::string const& library, bool from_stores, std::string const& purpose)
{
    if (path.empty()) return git_tree(url, commit, tag, false, git, library, from_stores);
    std::string const name = "git-" + commit + "-" + sha256_hex(path).substr(0, 16);
    return ensure(state_->root / "sources" / name, "exporting '" + path + "' of " + commit + " of " + url, [&](fs::path const& staging) -> result<void> {
        auto repo = git_repository(url, commit, tag, git, library, from_stores, purpose);
        if (!repo) return std::unexpected{repo.error()};
        fs::path const log = state_->tmp / "git.log";
        fs::path const tar = state_->tmp / (name + ".tar");
        auto archived = run_git(git, {"--git-dir=" + path_to_utf8(*repo), "archive", "--format=tar", "-o", path_to_utf8(tar), commit + ":" + path},
            state_->tmp, log);
        if (!archived) return fail("the commit " + commit + " of " + url + " has no directory '" + path + "': " + archived.error().message);
        auto extracted = extract_archive(tar, staging, top_level::keep);
        std::error_code ec;
        fs::remove(tar, ec);
        if (!extracted) return extracted;
        fs::create_directories(staging, ec);
        return {};
    });
}

}
