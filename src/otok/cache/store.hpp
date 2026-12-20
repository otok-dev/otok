// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "otok/cache/shared.hpp"
#include "otok/core/error.hpp"
#include "otok/core/file_lock.hpp"
#include "otok/fetch/git.hpp"
#include "otok/fetch/http.hpp"
#include "otok/fetch/locations.hpp"

// The cache directory (docs/formats/cache.md): downloads by content, unpacked sources, entries created
// under per-entry locks and published by an atomic rename.
namespace otok {

// The layout version this otok reads and writes (cache.md 2).
inline constexpr int cache_layout = 1;

struct cache_download
{
    std::string url;
    std::string sha256;  // 64 lowercase hex digits
    std::vector<std::string> mirrors{};  // other URLs of the file, tried after `url` (recipe-toml.md 4)
    std::string library{};              // whose input it is, for mirrors-only of some libraries; may be empty
    // false: taken only from the stores with `publish-sources` (cache.md 12.5): an input of a recipe otok publish
    // publishes; still pushed to them when downloaded
    bool from_stores = true;
};

// A store of the shared build cache holding input archives (cache.md 12.5, config.md 2.3).
struct source_store
{
    shared_store store;
    bool push = false;          // the archives downloaded from elsewhere are uploaded to it
    bool push_local = false;    // also those whose `url` is a file of this machine
    bool publish = false;       // asked also for the inputs of cache_download::from_stores false (`publish-sources`)
};

// What the uploads of input archives to the stores did (cache_store::finish_uploads): lines to show and warnings.
struct upload_report
{
    std::vector<std::string> pushed;
    std::vector<std::string> warnings;
};

// Messages about what the cache is doing; either may be empty.
struct cache_notices
{
    // for another process holding an entry's lock; never for another thread of this one (the builds of otok publish,
    // docs/PLAN.md decision 145)
    std::function<void(std::string const& what)> waiting{};
    std::function<void(std::string const& what)> fetching{};  // before a download or a git fetch starts
    std::function<void(std::string const& what)> warning{};   // a store of the build cache that failed (cache.md 12.5)
};

// Whose holding of an entry's lock cache_store::ensure waited for.
enum class entry_wait
{
    none,
    this_process,   // another thread of this process: the builds of otok publish (docs/PLAN.md decision 145)
    other_process
};

// How a process uses the cache (cache.md 8): every otok process shares it, `otok clean` has it alone.
enum class cache_access
{
    shared,
    exclusive
};

// Parts of the cache `otok clean` removes (cache.md 8); none selected: all of them.
struct cache_parts
{
    bool downloads = false;   // downloads/
    bool sources = false;     // sources/ and git/
    bool builds = false;      // builds/ and failed/
};

struct cleaned_directory
{
    std::string name;         // "downloads", "git", …
    std::uintmax_t bytes = 0;
};

struct collected_garbage
{
    std::size_t entries = 0;
    std::uintmax_t bytes = 0;
};

class cache_store
{
public:
    // Opens the cache in `root`, creating it if needed: checks the layout, writes the marker files,
    // creates this process's tmp directory and removes those of processes that no longer run. Holds
    // `cache.lock` for as long as the store lives, shared or exclusive: an exclusive opener waits for
    // every other otok process to finish (with a waiting notice), and they wait for it.
    static result<cache_store> open(std::filesystem::path const& root, cache_notices notices = {},
        cache_access access = cache_access::shared);

    // Opens the cache for exclusive access when no other otok process uses it; nothing when one does.
    static result<std::optional<cache_store>> try_open_exclusive(std::filesystem::path const& root);

    // Whether the automatic garbage collection is due (cache.md 9): `gc-stamp` missing or more than a
    // day old.
    static bool garbage_collection_due(std::filesystem::path const& root);

    // Removes the selected parts of a cache opened with exclusive access, or with `dry_run` only
    // measures them. One result per directory present, with its size before removal.
    result<std::vector<cleaned_directory>> clean(cache_parts parts, bool dry_run);

    // Removes the entries of the selected parts unused for more than `days` days (0: every entry) from a
    // cache opened with exclusive access, or with `dry_run` only measures them; writes `gc-stamp`
    // unless `dry_run` (cache.md 9).
    result<collected_garbage> collect_garbage(cache_parts parts, std::int64_t days, bool dry_run);

    // Marks an entry as used now (cache.md 9): its modification time, when more than a day old.
    void mark_used(std::filesystem::path const& entry) const;

    std::filesystem::path const& root() const noexcept;
    std::filesystem::path const& tmp() const noexcept;  // this process's tmp directory, a session's own in it

    // `build` in the tmp directory of the store opened, shared by its sessions: the work directories of the builds
    // (cache.md 7.1), under one virtual drive of the process (core/virtual_drives) whatever sessions build.
    std::filesystem::path const& builds() const noexcept;

    // A store over the same opening (the same locks, `builds`) with its own notices, offline setting, mirrors and tmp
    // directory, `session-<n>` in the opener's, removed with the session: what one command of several run at once in the
    // process uses (the projects of otok publish), whose files in tmp keep their names apart.
    result<cache_store> session(cache_notices notices = {}) const;

    // Offline (cache.md 6.1): nothing is downloaded or fetched; what is missing is an error.
    void set_offline(bool offline) noexcept;
    bool offline() const noexcept;

    // The locations of inputs a project and the machine add (otok-toml.md 10, config.md 2.1), tried as
    // cache.md 3.1 and 4 say.
    void set_mirrors(fetch_locations mirrors);

    // The stores of the shared build cache asked for input archives and given those downloaded elsewhere (cache.md 12.5),
    // in the order they are asked; `pushed_by` is the user the descriptors of the packs pushed name (cache.md 12.1).
    void set_source_stores(std::vector<source_store> stores, std::string pushed_by = {});

    // Waits for the uploads of input archives under way (cache.md 12.5) and tells what they did; garbage collection and the
    // end of the command come after it. Destroying the store waits for them too, telling nothing.
    upload_report finish_uploads();

    // Uploads the files of `downloads` the cache holds to those of `to` with `push` now (otok cache push, cache.md 12.5): per
    // store and file, a line telling of it when this upload added it, nothing when it was there, or an error.
    std::vector<result<std::string>> push_downloads(std::span<cache_download const> downloads, std::span<source_store const> to) const;

    // The same for git commits (cache.md 12.5): the pack of each commit of `commits` (repository URL, commit) the cache holds.
    std::vector<result<std::string>> push_commits(std::span<std::pair<std::string, std::string> const> commits, git_tool const& git,
        std::span<source_store const> to) const;

    std::filesystem::path download_path(std::string const& sha256) const;

    // Makes sure every file is in downloads/sha256/, downloading what is missing (several at once, the
    // locations of one file one after another) and checking each against its sha256. One result per
    // request, in order.
    std::vector<result<std::filesystem::path>> fetch(std::span<cache_download const> downloads, http_settings const& settings);

    // Downloads the file at `url`, whose sha256 is not known yet, into downloads/sha256/ (cache.md 3), and gives its sha256: what
    // `otok bump` fetches of a new version, which the build that follows finds there (docs/PLAN.md decision 146).
    result<std::string> fetch_new(std::string const& url, http_settings const& settings);

    // sources/archive-<sha256>/: the archive downloads/sha256/<sha256> (present already) unpacked.
    result<std::filesystem::path> unpacked_archive(std::string const& sha256);

    // sources/git-<commit>[-submodules]/ (cache.md 4, 5): the tree of `commit` of the repository at
    // `url`, fetched into git/<url key>/ when missing, with the bytes of the git objects (no line-ending
    // conversion, filters or export attributes). `tag` (may be empty) is the tag of the commit, fetched
    // first; a tag pointing elsewhere is an error. With `submodules`, every submodule is checked out at
    // its recorded commit, recursively. `library` names whose input it is (mirrors-only), may be empty. Without
    // `from_stores`, the commits are asked only of the stores with `publish-sources` (cache_download::from_stores). Not `shared`
    // (an index read through git, docs/PLAN.md decision 184): the stores of the build cache are neither asked for the commit
    // nor given it.
    result<std::filesystem::path> git_tree(std::string const& url, std::string const& commit, std::string const& tag,
        bool submodules, git_tool const& git, std::string const& library = {}, bool from_stores = true, bool shared = true);

    // sources/git-<commit>-<path hash>/ (cache.md 5): the directory `path` of `commit` alone, at the root of
    // the entry, for recipe trees; the whole tree of git_tree when `path` is empty. `purpose` says what the commit is fetched
    // for in the notices of fetching it ("the recipe zlib 1.3.2 (r1)"); empty: the URL alone.
    result<std::filesystem::path> git_directory(std::string const& url, std::string const& commit, std::string const& tag,
        std::string const& path, git_tool const& git, std::string const& library = {}, bool from_stores = true,
        std::string const& purpose = {});

    // The entry `entry` (a path in the cache), created if missing (cache.md 6): `make` builds it in a
    // staging path under tmp(), which is then renamed to `entry`. `description` names it in wait notices. `waited`, when
    // given, tells whose holding of the entry it waited for: another process's, or another thread's of this one.
    result<std::filesystem::path> ensure(std::filesystem::path const& entry, std::string const& description,
        std::function<result<void>(std::filesystem::path const& staging)> const& make,
        entry_wait* waited = nullptr);

    // Removes the entry `entry`, found damaged (cache.md 6.2): under its lock, and only if `damaged` still says so (another
    // process may have built it again meanwhile), renamed into tmp() first so that nobody sees it half removed. Nothing
    // when it is gone. An entry that cannot be renamed (a file of it held open) is an error naming it.
    result<void> discard(std::filesystem::path const& entry, std::string const& description,
        std::function<bool(std::filesystem::path const& entry)> const& damaged);

    // The key of the project in `project_dir` in `projects/` and `dev/`: the first 32 hex digits of the SHA-256 of its
    // identity_path, so every way to name the directory (a drive letter in another case, a link) gives the same key.
    static std::string project_key(std::filesystem::path const& project_dir);

    // The lock of the project in `project_dir` (cache.md 6.3), exclusive for a command that writes it: waited for, with the
    // PID of its holder in the notice; held while the returned lock lives.
    result<file_lock> hold_project(std::filesystem::path const& project_dir, bool exclusive);

private:
    // git/<url key>/ containing `commit`.
    result<std::filesystem::path> git_repository(std::string const& url, std::string const& commit, std::string const& tag,
        git_tool const& git, std::string const& library, bool from_stores, std::string const& purpose = {}, bool shared = true);

    // open and try_open_exclusive; without `wait`, nothing when cache.lock is held in a conflicting mode.
    static result<std::optional<cache_store>> open_with(std::filesystem::path const& root, cache_notices notices, cache_access access,
        bool wait);

    struct state;
    explicit cache_store(std::unique_ptr<state> s);
    std::shared_ptr<state> state_;
};

}
