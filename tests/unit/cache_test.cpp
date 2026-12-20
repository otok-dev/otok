// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

// The cache directory: docs/formats/cache.md.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

#include "otok/cache/shared.hpp"
#include "otok/cache/store.hpp"
#include "otok/core/build_info.hpp"
#include "otok/fetch/archive.hpp"
#include "otok/core/file_lock.hpp"
#include "otok/core/fs.hpp"
#include "otok/core/process.hpp"
#include "otok/core/sha256.hpp"
#include "otok/fetch/git.hpp"
#include "otok/fetch/http.hpp"
#include "test_util.hpp"

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#undef small  // rpcndr.h's, through aclapi.h
#endif

using namespace otok;

namespace {

std::string const abc_sha256 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

std::size_t count_entries(std::filesystem::path const& dir)
{
    std::error_code ec;
    std::size_t n = 0;
    for ([[maybe_unused]] auto const& e : std::filesystem::directory_iterator{dir, ec}) ++n;
    return n;
}

void write_source_archive(std::filesystem::path const& file)
{
    test::write_tar_gz(file, {{"pkg-1.0/README", "readme\n"}, {"pkg-1.0/src/main.c", "int main;\n"}});
}

}

TEST(cache, opens_and_marks_the_directory)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    std::filesystem::path tmp;
    {
        auto cache = cache_store::open(root);
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        EXPECT_EQ(read_file(root / "layout").value_or("?"), "1\n");
        EXPECT_EQ(read_file(root / "CACHEDIR.TAG").value_or("?").substr(0, 43), "Signature: 8a477f597d28d172789f06886806bc55");
        tmp = cache->tmp();
        EXPECT_TRUE(std::filesystem::is_directory(tmp));
        EXPECT_EQ(tmp.parent_path(), root / "tmp");
    }
    EXPECT_FALSE(std::filesystem::exists(tmp));  // removed when the process is done with the cache
    auto again = cache_store::open(root);
    EXPECT_TRUE(again.has_value()) << again.error().message;
}

// cache.md 6.3: one otok writes a project at a time, with the holder's PID in the notice of who waits; readers together
TEST(cache, holds_projects)
{
    test::temp_dir dir;
    std::filesystem::path const project = dir.path() / "app";
    std::atomic<int> waits{0};
    std::string notice;
    std::mutex m;
    auto cache = cache_store::open(dir.path() / "cache", {.waiting = [&](std::string const& what) {
        std::lock_guard lock{m};
        notice = what;
        ++waits;
    }});
    ASSERT_TRUE(cache) << cache.error().message;

    // readers beside each other
    {
        auto a = cache->hold_project(project, false);
        ASSERT_TRUE(a) << a.error().message;
        auto b = cache->hold_project(project, false);
        ASSERT_TRUE(b) << b.error().message;
    }
    EXPECT_EQ(waits.load(), 0);

    // a writer waits for a writer, told who it is; another project is not held
    auto first = cache->hold_project(project, true);
    ASSERT_TRUE(first) << first.error().message;
    auto elsewhere = cache->hold_project(dir.path() / "other", true);
    ASSERT_TRUE(elsewhere) << elsewhere.error().message;
    EXPECT_EQ(waits.load(), 0);
    std::atomic<bool> got{false};
    std::thread second{[&] {
        auto lock = cache->hold_project(project, true);
        EXPECT_TRUE(lock) << lock.error().message;
        got = true;
    }};
    while (waits.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds{10});
    EXPECT_FALSE(got.load());
    {
        std::lock_guard lock{m};
        EXPECT_EQ(notice, "waiting for another otok process: working in the project '" + path_to_utf8(project) + "' (PID "
            + std::to_string(current_process_id()) + ")");
    }
    first->release();  // as when its process ends
    second.join();
    EXPECT_TRUE(got.load());

    // a reader waits for a writer too
    waits = 0;
    auto writer = cache->hold_project(project, true);
    ASSERT_TRUE(writer) << writer.error().message;
    std::thread reader{[&] { EXPECT_TRUE(cache->hold_project(project, false)); }};
    while (waits.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds{10});
    writer->release();
    reader.join();
    // nothing of it in the project
    EXPECT_FALSE(std::filesystem::exists(project));
}

// cache.md 6.3: one key for every way to name a project's directory, so two otok reaching it otherwise still wait for
// each other
TEST(cache, keys_projects_by_their_directory)
{
    test::temp_dir dir;
    std::filesystem::create_directories(dir.path() / "App" / "sub");
    std::filesystem::path const project = dir.path() / "App";
    std::string const key = cache_store::project_key(project);
    EXPECT_EQ(key.size(), 32u);
    EXPECT_EQ(cache_store::project_key(project / "sub" / ".."), key);
    EXPECT_EQ(cache_store::project_key(project / "."), key);
    EXPECT_EQ(cache_store::project_key(dir.path() / "App" / ""), key);
    EXPECT_NE(cache_store::project_key(project / "sub"), key);
#ifdef _WIN32
    // the drive letter and the components in another case
    std::wstring text = project.native();
    for (auto& c : text) c = static_cast<wchar_t>(std::iswupper(c) ? std::towlower(c) : std::towupper(c));
    EXPECT_EQ(cache_store::project_key(std::filesystem::path{text}), key) << path_to_utf8(std::filesystem::path{text});
    std::wstring slashes = project.native();
    std::replace(slashes.begin(), slashes.end(), L'\\', L'/');
    EXPECT_EQ(cache_store::project_key(std::filesystem::path{slashes}), key);
#else
    std::filesystem::create_directory_symlink(project, dir.path() / "link");
    EXPECT_EQ(cache_store::project_key(dir.path() / "link"), key);
#endif
    // a directory that is not there yet keeps its key once made
    std::string const later = cache_store::project_key(dir.path() / "later");
    std::filesystem::create_directory(dir.path() / "later");
    EXPECT_EQ(cache_store::project_key(dir.path() / "later"), later);
}

TEST(cache, refuses_foreign_and_newer_directories)
{
    test::temp_dir dir;
    dir.write("photos/cat.jpg", "jpeg");
    auto foreign = cache_store::open(dir.path() / "photos");
    ASSERT_FALSE(foreign.has_value());
    EXPECT_EQ(foreign.error().message, "'" + path_to_utf8(dir.path() / "photos")
        + "' is not empty and does not look like an otok cache (it contains 'cat.jpg'); set cache-dir to another directory");
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "photos" / "layout"));

    dir.write("newer/layout", "2\n");
    auto newer = cache_store::open(dir.path() / "newer");
    ASSERT_FALSE(newer.has_value());
    EXPECT_EQ(newer.error().message.find("the cache '" + path_to_utf8(dir.path() / "newer") + "' has layout 2, which is newer"), 0u)
        << newer.error().message;
}

TEST(cache, removes_tmp_directories_of_finished_processes)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    dir.write("cache/tmp/111-dead/partial.tar.gz", "x");      // crashed: lock file left, not held
    dir.write("cache/tmp/111-dead.lock", "");
    dir.write("cache/tmp/222-nolock/x", "x");                 // no lock file at all
    dir.write("cache/tmp/333-alive/x", "x");                  // another process still running
    auto alive = file_lock::acquire(root / "tmp" / "333-alive.lock");
    ASSERT_TRUE(alive.has_value());
    // being made by another cache_store, which has created its lock file and not locked it yet
    dir.write("cache/tmp/444-starting.lock", "");
    dir.write("cache/tmp/444-starting/x", "x");
    dir.write("cache/tmp/555-starting/x", "x");                // its lock file not listed yet
    // the dead ones, older than a minute
    auto const old = std::filesystem::file_time_type::clock::now() - std::chrono::minutes{5};
    for (char const* name : {"111-dead", "111-dead.lock", "222-nolock"}) std::filesystem::last_write_time(root / "tmp" / name, old);

    auto cache = cache_store::open(root);
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    EXPECT_FALSE(std::filesystem::exists(root / "tmp" / "111-dead"));
    EXPECT_FALSE(std::filesystem::exists(root / "tmp" / "111-dead.lock"));
    EXPECT_FALSE(std::filesystem::exists(root / "tmp" / "222-nolock"));
    EXPECT_TRUE(std::filesystem::exists(root / "tmp" / "333-alive" / "x"));
    EXPECT_TRUE(std::filesystem::exists(root / "tmp" / "444-starting.lock"));
    EXPECT_TRUE(std::filesystem::exists(root / "tmp" / "444-starting" / "x"));
    EXPECT_TRUE(std::filesystem::exists(root / "tmp" / "555-starting" / "x"));
}

// cache.md 7: a session shares the opening and the work directories of builds, and keeps its own tmp directory, settings
// and notices (the projects otok publish builds at once, whose files in tmp have the same names)
TEST(cache, sessions_share_the_builds)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    std::vector<std::string> said;
    auto opened = cache_store::open(root, {.waiting = [&](std::string const& what) { said.push_back("opened: " + what); }});
    ASSERT_TRUE(opened.has_value()) << opened.error().message;
    EXPECT_EQ(opened->builds(), opened->tmp() / "build");

    std::filesystem::path first_tmp;
    {
        auto first = opened->session();
        auto second = opened->session();
        ASSERT_TRUE(first.has_value()) << first.error().message;
        ASSERT_TRUE(second.has_value()) << second.error().message;
        EXPECT_EQ(first->root(), root);
        EXPECT_EQ(first->builds(), opened->builds());
        EXPECT_EQ(second->builds(), opened->builds());
        first_tmp = first->tmp();
        EXPECT_EQ(first_tmp.parent_path(), opened->tmp());
        EXPECT_EQ(second->tmp().parent_path(), opened->tmp());
        EXPECT_NE(first_tmp, second->tmp());
        EXPECT_TRUE(std::filesystem::is_directory(first_tmp));
        // a session of a session is one of the store opened
        auto third = first->session();
        ASSERT_TRUE(third.has_value()) << third.error().message;
        EXPECT_EQ(third->tmp().parent_path(), opened->tmp());

        first->set_offline(true);
        EXPECT_TRUE(first->offline());
        EXPECT_FALSE(second->offline());
        EXPECT_FALSE(opened->offline());
        std::ofstream{first_tmp / "git.log"} << "x";
    }
    // gone with the session; the opener's tmp stays while it lives
    EXPECT_FALSE(std::filesystem::exists(first_tmp));
    EXPECT_TRUE(std::filesystem::is_directory(opened->tmp()));
    EXPECT_TRUE(said.empty());
}

// cache.md 6, docs/PLAN.md decision 145: an entry another thread of the process makes is waited for silently, one another
// process makes with a notice
TEST(cache, waits_for_other_processes_aloud)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    std::mutex m;
    std::vector<std::string> said;
    auto const notices = [&](std::string who) {
        return cache_notices{.waiting = [&, who](std::string const& what) {
            std::lock_guard lock{m};
            said.push_back(who + ": " + what);
        }};
    };
    auto opened = cache_store::open(root, notices("opened"));
    ASSERT_TRUE(opened.has_value()) << opened.error().message;
    auto first = opened->session(notices("first"));
    auto second = opened->session(notices("second"));
    ASSERT_TRUE(first.has_value() && second.has_value());
    // a second opening of the cache: another process, as the lock files see it
    auto other = cache_store::open(root, notices("other"));
    ASSERT_TRUE(other.has_value()) << other.error().message;

    // `holder` makes `entry` until it is let go, `waiter` asks for it meanwhile
    auto const make_while = [&](cache_store& holder, cache_store& waiter, std::filesystem::path const& entry) {
        std::promise<void> started, go;
        std::shared_future<void> let_go = go.get_future().share();
        auto made = std::async(std::launch::async, [&] {
            return holder.ensure(entry, "making it", [&](std::filesystem::path const& staging) -> result<void> {
                std::filesystem::create_directories(staging);
                started.set_value();
                let_go.wait();
                return {};
            });
        });
        started.get_future().wait();
        entry_wait waited = entry_wait::none;
        auto asked = std::async(std::launch::async, [&] {
            return waiter.ensure(entry, "making it", [](std::filesystem::path const&) -> result<void> { return fail("made twice"); }, &waited);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds{300});  // the waiter at the lock
        go.set_value();
        EXPECT_TRUE(made.get().has_value());
        auto got = asked.get();
        EXPECT_TRUE(got.has_value()) << got.error().message;
        return waited;
    };
    EXPECT_NE(make_while(*first, *second, root / "builds" / "one"), entry_wait::other_process);
    EXPECT_TRUE(said.empty()) << said.front();
    EXPECT_EQ(make_while(*first, *other, root / "builds" / "two"), entry_wait::other_process);
    EXPECT_EQ(said, std::vector<std::string>{"other: waiting for another otok process: making it"});
}

TEST(cache, fetches_downloads_once)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");

    std::vector<cache_download> const downloads{{url, abc_sha256}, {url, abc_sha256}};
    auto results = cache->fetch(downloads, {});
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[0].has_value()) << results[0].error().message;
    ASSERT_TRUE(results[1].has_value()) << results[1].error().message;
    EXPECT_EQ(*results[0], cache->download_path(abc_sha256));
    EXPECT_EQ(read_file(*results[0]).value_or("?"), "abc");
    EXPECT_EQ(count_entries(cache->tmp()), 0u);

    // present: not downloaded again (the upstream file is gone)
    std::filesystem::remove(dir.path() / "upstream" / "abc.txt");
    auto again = cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {});
    ASSERT_TRUE(again[0].has_value()) << again[0].error().message;

    // a wrong hash leaves nothing in the cache
    dir.write("upstream/other.txt", "other");
    std::string const wrong(64, '1');
    auto bad = cache->fetch(std::vector<cache_download>{{file_url(dir.path() / "upstream" / "other.txt"), wrong}}, {});
    ASSERT_FALSE(bad[0].has_value());
    EXPECT_NE(bad[0].error().message.find("does not match its sha256"), std::string::npos) << bad[0].error().message;
    EXPECT_FALSE(std::filesystem::exists(cache->download_path(wrong)));
}

TEST(cache, downloads_from_mirrors)
{
    test::temp_dir dir;
    dir.write("wrong/abc.txt", "not abc");
    dir.write("right/abc.txt", "abc");
    std::vector<std::string> fetching;
    auto cache = cache_store::open(dir.path() / "cache", {.fetching = [&](std::string const& what) { fetching.push_back(what); }});
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    std::string const gone = file_url(dir.path() / "gone" / "abc.txt");
    std::string const wrong = file_url(dir.path() / "wrong" / "abc.txt");
    std::string const right = file_url(dir.path() / "right" / "abc.txt");

    // the url fails, the first mirror has another file, the second gives it
    auto r = cache->fetch(std::vector<cache_download>{{gone, abc_sha256, {wrong, right}}}, {});
    ASSERT_TRUE(r[0].has_value()) << r[0].error().message;
    EXPECT_EQ(read_file(*r[0]).value_or("?"), "abc");
    EXPECT_EQ(fetching, (std::vector<std::string>{"downloading " + gone, "downloading " + wrong, "downloading " + right}));
    EXPECT_EQ(count_entries(cache->tmp()), 0u);

    // none gives it: every location is named
    std::string const other(64, '3');
    auto bad = cache->fetch(std::vector<cache_download>{{gone, other, {wrong}}}, {});
    ASSERT_FALSE(bad[0].has_value());
    std::string const& message = bad[0].error().message;
    EXPECT_EQ(message.find("no location of " + gone + " gave the file:\n  cannot download " + gone + ": "), 0u) << message;
    EXPECT_NE(message.find("\n  the download of " + wrong + " does not match its sha256:\n      expected " + other), std::string::npos) << message;
    EXPECT_FALSE(std::filesystem::exists(cache->download_path(other)));
}

TEST(cache, machine_mirrors_come_first)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    dir.write("assets/" + abc_sha256, "abc");
    dir.write("proxy/abc.txt", "abc");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    std::vector<std::string> fetching;
    auto const fresh = [&](std::string const& name) {
        fetching.clear();
        return cache_store::open(dir.path() / name, {.fetching = [&](std::string const& what) { fetching.push_back(what); }});
    };

    {
        auto cache = fresh("cache-assets");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({.machine = {{file_url(dir.path() / "assets") + "/{sha256}"}, {}, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + file_url(dir.path() / "assets" / abc_sha256)});
    }
    {
        // a rewritten URL before the recipe's
        auto cache = fresh("cache-rewrite");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({.machine = {{}, {{file_url(dir.path() / "upstream"), file_url(dir.path() / "proxy")}}, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + file_url(dir.path() / "proxy" / "abc.txt")});
    }
    {
        // mirrors-only: never the recipe's locations
        auto cache = fresh("cache-only");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({.machine = {{}, {}, true}});
        auto r = cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {});
        ASSERT_FALSE(r[0].has_value());
        EXPECT_EQ(r[0].error().message, "no asset-mirror or url-rewrite covers " + url + ", and mirrors-only is set");
        EXPECT_TRUE(fetching.empty());

        cache->set_mirrors({.machine = {{file_url(dir.path() / "empty") + "/{sha256}"}, {}, true}});
        r = cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {});
        ASSERT_FALSE(r[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + file_url(dir.path() / "empty" / abc_sha256)});
    }
}

TEST(cache, project_locations_and_libraries)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    dir.write("mine/abc.txt", "abc");
    dir.write("corp/" + abc_sha256, "abc");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    url_rewrite const mine{url, file_url(dir.path() / "mine" / "abc.txt")};
    input_mirrors const corp{{file_url(dir.path() / "corp") + "/{sha256}"}};
    std::vector<std::string> fetching;
    auto const fresh = [&](std::string const& name) {
        fetching.clear();
        return cache_store::open(dir.path() / name, {.fetching = [&](std::string const& what) { fetching.push_back(what); }});
    };

    {
        // the project's rewrite before the machine's mirror
        auto cache = fresh("cache-project");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({{{}, {mine}}, corp});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256, {}, "abc"}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + mine.to});
    }
    {
        // the machine's mirrors-only for this library: not the project's locations
        auto cache = fresh("cache-corp");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        input_mirrors strict = corp;
        strict.mirrors_only_libraries = {"abc"};
        cache->set_mirrors({{{}, {mine}}, strict});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256, {}, "abc"}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + file_url(dir.path() / "corp" / abc_sha256)});
    }
}

TEST(cache, concurrent_processes_share_entries)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    auto run = [&] {
        auto cache = cache_store::open(dir.path() / "cache");
        if (!cache) return std::string{"open: "} + cache.error().message;
        auto r = cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {});
        return r[0] ? std::string{"ok"} : r[0].error().message;
    };
    std::vector<std::future<std::string>> runs;
    for (int i = 0; i < 6; ++i) runs.push_back(std::async(std::launch::async, run));
    for (auto& r : runs) EXPECT_EQ(r.get(), "ok");
}

TEST(cache, unpacks_archives_once)
{
    test::temp_dir dir;
    write_source_archive(dir.path() / "pkg-1.0.tar.gz");
    std::string const sha256 = sha256_file(dir.path() / "pkg-1.0.tar.gz").value_or("?");
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    auto fetched = cache->fetch(std::vector<cache_download>{{file_url(dir.path() / "pkg-1.0.tar.gz"), sha256}}, {});
    ASSERT_TRUE(fetched[0].has_value()) << fetched[0].error().message;

    auto source = cache->unpacked_archive(sha256);
    ASSERT_TRUE(source.has_value()) << source.error().message;
    EXPECT_EQ(*source, cache->root() / "sources" / ("archive-" + sha256));
    EXPECT_EQ(read_file(*source / "src" / "main.c").value_or("?"), "int main;\n");
    auto again = cache->unpacked_archive(sha256);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(*again, *source);

    // a slice gets its own copy
    auto copied = copy_tree(*source, dir.path() / "slice" / "source");
    ASSERT_TRUE(copied.has_value()) << copied.error().message;
    dir.write("slice/source/src/main.c", "patched\n");
    EXPECT_EQ(read_file(*source / "src" / "main.c").value_or("?"), "int main;\n");
}

TEST(cache, failed_entries_leave_nothing)
{
    test::temp_dir dir;
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    std::filesystem::path const entry = cache->root() / "sources" / "broken";
    auto r = cache->ensure(entry, "broken", [](std::filesystem::path const& staging) -> result<void> {
        std::filesystem::create_directories(staging / "half");
        return fail("no luck");
    });
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().message, "no luck");
    EXPECT_FALSE(std::filesystem::exists(entry));
    EXPECT_EQ(count_entries(cache->tmp()), 0u);

    auto missing = cache->unpacked_archive(std::string(64, '2'));  // not downloaded
    EXPECT_FALSE(missing.has_value());
}

namespace {

// Runs git in `dir` for setting up test repositories; fails the test on error.
std::string git_in(git_tool const& git, std::filesystem::path const& dir, std::vector<std::string> args)
{
    std::vector<std::string> full{"-c", "user.name=otok test", "-c", "user.email=test@otok.invalid", "-c", "core.autocrlf=false",
        "-c", "protocol.file.allow=always", "-c", "init.defaultBranch=main"};
    full.insert(full.end(), args.begin(), args.end());
    auto out = run_git(git, full, dir, dir.parent_path() / "setup.log", true);
    EXPECT_TRUE(out.has_value()) << (out ? "" : out.error().message);
    std::string text = out.value_or("");
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

struct repositories
{
    std::string lib_url, lib_commit, sub_commit;
};

// dir/sub: include/sub.h. dir/lib: files that test the export, and deps/sub as a submodule with the
// relative URL ../sub.
repositories make_repositories(git_tool const& git, test::temp_dir const& dir)
{
    dir.write("sub/include/sub.h", "int sub;\n");
    git_in(git, dir.path() / "sub", {"init", "-q"});
    git_in(git, dir.path() / "sub", {"add", "."});
    git_in(git, dir.path() / "sub", {"commit", "-q", "-m", "sub"});

    dir.write("lib/crlf.txt", "a\nb\n");        // checked out as CRLF by git; the object has LF
    dir.write("lib/ignored.txt", "kept\n");     // export-ignore must not apply
    dir.write("lib/run.sh", "#!/bin/sh\n");
    dir.write("lib/.gitattributes", "crlf.txt text eol=crlf\nignored.txt export-ignore\n");
    std::filesystem::path const lib = dir.path() / "lib";
    git_in(git, lib, {"init", "-q"});
    git_in(git, lib, {"add", "."});
    git_in(git, lib, {"update-index", "--chmod=+x", "run.sh"});
    git_in(git, lib, {"submodule", "add", "-q", file_url(dir.path() / "sub"), "deps/sub"});
    git_in(git, lib, {"config", "-f", ".gitmodules", "submodule.deps/sub.url", "../sub"});
    git_in(git, lib, {"add", ".gitmodules"});
    git_in(git, lib, {"commit", "-q", "-m", "lib"});
    std::string const first = git_in(git, lib, {"rev-parse", "HEAD"});
    // v1.0 (annotated) names the commit the tests use; v2.0 a later one
    git_in(git, lib, {"tag", "-a", "v1.0", "-m", "release 1.0"});
    dir.write("lib/second.txt", "2\n");
    git_in(git, lib, {"add", "second.txt"});
    git_in(git, lib, {"commit", "-q", "-m", "second"});
    git_in(git, lib, {"tag", "v2.0"});
    return {file_url(lib), first, git_in(git, dir.path() / "sub", {"rev-parse", "HEAD"})};
}

}

TEST(cache, git_trees)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    ASSERT_EQ(r.lib_commit.size(), 40u);
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;

    auto tree = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git);
    ASSERT_TRUE(tree.has_value()) << tree.error().message;
    EXPECT_EQ(*tree, cache->root() / "sources" / ("git-" + r.lib_commit));
    EXPECT_EQ(read_file(*tree / "crlf.txt").value_or("?"), "a\nb\n");     // the bytes of the object
    EXPECT_EQ(read_file(*tree / "ignored.txt").value_or("?"), "kept\n");
    EXPECT_FALSE(std::filesystem::exists(*tree / ".git"));
    EXPECT_FALSE(std::filesystem::exists(*tree / "deps" / "sub" / "include"));
#ifndef _WIN32
    auto const perms = std::filesystem::status(*tree / "run.sh").permissions();
    EXPECT_NE(perms & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
#endif

    auto with_submodules = cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git);
    ASSERT_TRUE(with_submodules.has_value()) << with_submodules.error().message;
    EXPECT_EQ(with_submodules->filename(), "git-" + r.lib_commit + "-submodules");
    EXPECT_EQ(read_file(*with_submodules / "deps" / "sub" / "include" / "sub.h").value_or("?"), "int sub;\n");
    // the submodule's tree is an entry of its own, top-level directory kept
    EXPECT_TRUE(std::filesystem::exists(cache->root() / "sources" / ("git-" + r.sub_commit + "-submodules") / "include" / "sub.h"));

    // the bytes of the objects whatever the machine's git says (Git for Windows' system gitconfig sets core.autocrlf): the
    // repository's info/attributes, and the settings run_git gives (decision 182)
    {
        dir.write("crlf.gitconfig", "[core]\n\tautocrlf = true\n\teol = crlf\n");
        git_tool crlf_git = *git;
        crlf_git.env["GIT_CONFIG_GLOBAL"] = path_to_utf8(dir.path() / "crlf.gitconfig");
        auto other = cache_store::open(dir.path() / "crlf-cache");
        ASSERT_TRUE(other.has_value()) << other.error().message;
        auto crlf_tree = other->git_tree(r.lib_url, r.lib_commit, {}, false, crlf_git);
        ASSERT_TRUE(crlf_tree.has_value()) << crlf_tree.error().message;
        EXPECT_EQ(read_file(*crlf_tree / "crlf.txt").value_or("?"), "a\nb\n");
        EXPECT_EQ(read_file(*crlf_tree / "ignored.txt").value_or("?"), "kept\n");
    }

    // everything is in the cache now: the upstream repositories are no longer needed
    std::filesystem::remove_all(dir.path() / "lib");
    std::filesystem::remove_all(dir.path() / "sub");
    auto again = cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git);
    ASSERT_TRUE(again.has_value()) << again.error().message;
}

// cache.md 5: the directory of a recipe alone, not the repository around it (docs/PLAN.md decision 46).
TEST(cache, git_directories)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    dir.write("repo/recipes/a/recipe.toml", "a\n");
    dir.write("repo/recipes/a/patches/fix.patch", "p\n");
    dir.write("repo/library.c", "int library;\n");
    git_in(*git, dir.path() / "repo", {"init", "-q"});
    git_in(*git, dir.path() / "repo", {"add", "."});
    git_in(*git, dir.path() / "repo", {"commit", "-q", "-m", "recipes"});
    std::string const commit = git_in(*git, dir.path() / "repo", {"rev-parse", "HEAD"});
    std::string const url = file_url(dir.path() / "repo");
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;

    auto recipe = cache->git_directory(url, commit, {}, "recipes/a", *git);
    ASSERT_TRUE(recipe.has_value()) << recipe.error().message;
    EXPECT_EQ(*recipe, cache->root() / "sources" / ("git-" + commit + "-94a1a5be95274cf3"));  // sha256("recipes/a")
    EXPECT_EQ(read_file(*recipe / "recipe.toml").value_or("?"), "a\n");
    EXPECT_EQ(read_file(*recipe / "patches" / "fix.patch").value_or("?"), "p\n");
    EXPECT_FALSE(std::filesystem::exists(*recipe / "library.c"));
    EXPECT_FALSE(std::filesystem::exists(cache->root() / "sources" / ("git-" + commit)));

    auto whole = cache->git_directory(url, commit, {}, "", *git);
    ASSERT_TRUE(whole.has_value()) << whole.error().message;
    EXPECT_EQ(*whole, cache->root() / "sources" / ("git-" + commit));

    auto missing = cache->git_directory(url, commit, {}, "recipes/zz", *git);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().message.find("the commit " + commit + " of " + url + " has no directory 'recipes/zz'"), 0u) << missing.error().message;
}

TEST(cache, git_errors)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;

    std::string const unknown(40, 'a');
    auto missing = cache->git_tree(r.lib_url, unknown, {}, false, *git);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().message, "the repository " + r.lib_url + " has no commit " + unknown);
    EXPECT_FALSE(std::filesystem::exists(cache->root() / "sources" / ("git-" + unknown)));

    auto nowhere = cache->git_tree(file_url(dir.path() / "nowhere"), r.lib_commit, {}, false, *git);
    ASSERT_FALSE(nowhere.has_value());
    EXPECT_EQ(nowhere.error().message.find("cannot fetch commit " + r.lib_commit + " from file://"), 0u) << nowhere.error().message;
}

TEST(cache, git_tags)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);

    {
        auto cache = cache_store::open(dir.path() / "cache-tag");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        auto tree = cache->git_tree(r.lib_url, r.lib_commit, "v1.0", false, *git);  // an annotated tag
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(read_file(*tree / "crlf.txt").value_or("?"), "a\nb\n");
        EXPECT_FALSE(std::filesystem::exists(*tree / "second.txt"));
    }
    {
        // a tag pointing elsewhere is an error, never a reason to build another commit
        auto cache = cache_store::open(dir.path() / "cache-moved");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        auto moved = cache->git_tree(r.lib_url, r.lib_commit, "v2.0", false, *git);
        ASSERT_FALSE(moved.has_value());
        EXPECT_NE(moved.error().message.find("the tag 'v2.0' of " + r.lib_url + " points to "), std::string::npos) << moved.error().message;
        EXPECT_NE(moved.error().message.find(", not to " + r.lib_commit + "; it was moved upstream"), std::string::npos) << moved.error().message;
    }
    {
        // a tag deleted upstream: the commit is fetched by its hash
        auto cache = cache_store::open(dir.path() / "cache-gone");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        auto tree = cache->git_tree(r.lib_url, r.lib_commit, "v0.9", false, *git);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
    }
}

TEST(cache, git_url_rewrite)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    std::string const elsewhere = file_url(dir.path() / "elsewhere" / "lib");
    std::vector<std::string> fetching;
    auto cache = cache_store::open(dir.path() / "cache", {.fetching = [&](std::string const& what) { fetching.push_back(what); }});
    ASSERT_TRUE(cache.has_value()) << cache.error().message;

    // the lock names a repository that is gone; the machine knows where it is now
    cache->set_mirrors({.machine = {{}, {{elsewhere, r.lib_url}}, true}});
    auto tree = cache->git_tree(elsewhere, r.lib_commit, "v1.0", false, *git);
    ASSERT_TRUE(tree.has_value()) << tree.error().message;
    EXPECT_EQ(fetching, std::vector<std::string>{"fetching " + r.lib_url + " (v1.0)"});
    // the repository belongs to the URL of the lock
    EXPECT_TRUE(std::filesystem::exists(cache->root() / "git" / git_url_key(elsewhere)));

    // a rewrite that fails moves on to the URL itself (another repository: the tree is exported again)
    std::filesystem::remove_all(cache->root() / "sources" / ("git-" + r.lib_commit));
    fetching.clear();
    cache->set_mirrors({.machine = {{}, {{r.lib_url, elsewhere}}, false}});
    auto second = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git);
    ASSERT_TRUE(second.has_value()) << second.error().message;
    EXPECT_EQ(fetching, (std::vector<std::string>{"fetching " + elsewhere + " (" + r.lib_commit + ")", "fetching " + r.lib_url + " (" + r.lib_commit + ")"}));

    // mirrors-only without a rule
    cache->set_mirrors({.machine = {{}, {}, true}});
    auto none = cache->git_tree(file_url(dir.path() / "sub"), r.sub_commit, {}, false, *git);
    ASSERT_FALSE(none.has_value());
    EXPECT_EQ(none.error().message, "no url-rewrite covers " + file_url(dir.path() / "sub") + ", and mirrors-only is set");

    // every location fails: both are named
    cache->set_mirrors({.machine = {{}, {{file_url(dir.path() / "sub"), elsewhere}}, false}});
    std::string const unknown(40, 'b');
    auto missing = cache->git_tree(file_url(dir.path() / "sub"), unknown, {}, false, *git);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().message.find("no location of " + file_url(dir.path() / "sub") + " gave commit " + unknown + ":\n  cannot fetch commit "), 0u)
        << missing.error().message;
}

TEST(cache, offline)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    dir.write("upstream/abc.txt", "abc");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    std::vector<std::string> fetching;
    auto cache = cache_store::open(dir.path() / "cache", {.fetching = [&](std::string const& what) { fetching.push_back(what); }});
    ASSERT_TRUE(cache.has_value()) << cache.error().message;

    // nothing is fetched, file:// and local repositories included
    cache->set_offline(true);
    auto missing = cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {});
    ASSERT_FALSE(missing[0].has_value());
    EXPECT_EQ(missing[0].error().message, url + " is not in the cache (--offline)");
    auto no_repo = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git);
    ASSERT_FALSE(no_repo.has_value());
    EXPECT_EQ(no_repo.error().message, "commit " + r.lib_commit + " of " + r.lib_url + " is not in the cache (--offline)");
    EXPECT_TRUE(fetching.empty());

    cache->set_offline(false);
    ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
    ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, "v1.0", false, *git).has_value());
    EXPECT_EQ(fetching, (std::vector<std::string>{"downloading " + url, "fetching " + r.lib_url + " (v1.0)"}));

    // what can be derived from the cache is created offline: a commit present in the repository is
    // exported (with submodules: the submodule was never fetched)
    cache->set_offline(true);
    EXPECT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
    std::filesystem::remove_all(cache->root() / "sources" / ("git-" + r.lib_commit));
    auto exported = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git);
    ASSERT_TRUE(exported.has_value()) << exported.error().message;
    auto without_sub = cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git);
    ASSERT_FALSE(without_sub.has_value());
    EXPECT_EQ(without_sub.error().message,
        "submodule 'deps/sub': commit " + r.sub_commit + " of " + resolve_submodule_url(r.lib_url, "../sub") + " is not in the cache (--offline)");
    EXPECT_EQ(fetching.size(), 2u);
}

TEST(cache, clean)
{
    test::temp_dir dir;
    write_source_archive(dir.path() / "pkg-1.0.tar.gz");
    std::string const sha256 = sha256_file(dir.path() / "pkg-1.0.tar.gz").value_or("?");
    std::uintmax_t const archive_size = std::filesystem::file_size(dir.path() / "pkg-1.0.tar.gz");
    std::filesystem::path const root = dir.path() / "cache";
    auto fill = [&] {
        auto cache = cache_store::open(root);
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{file_url(dir.path() / "pkg-1.0.tar.gz"), sha256}}, {})[0].has_value());
        ASSERT_TRUE(cache->unpacked_archive(sha256).has_value());
        dir.write("cache/builds/pkg/1.0-r1/slices/k/lib.a", "12345");
        dir.write("cache/failed/pkg-native-x86_64-20261024-120000/build.log", "log");
        auto refused = cache->clean({}, false);  // shared access
        ASSERT_FALSE(refused.has_value());
        EXPECT_EQ(refused.error().message, "cleaning needs the cache opened for exclusive access");
    };
    fill();

    auto cache = cache_store::open(root, {}, cache_access::exclusive);
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    auto measured = cache->clean({}, true);
    ASSERT_TRUE(measured.has_value()) << measured.error().message;
    ASSERT_EQ(measured->size(), 4u);  // no git/
    EXPECT_EQ((*measured)[0].name, "downloads");
    EXPECT_EQ((*measured)[0].bytes, archive_size);  // lock files are empty
    EXPECT_EQ((*measured)[1].name, "sources");
    EXPECT_EQ((*measured)[1].bytes, 17u);  // "readme\n", "int main;\n"
    EXPECT_EQ((*measured)[2].name, "builds");
    EXPECT_EQ((*measured)[2].bytes, 5u);
    EXPECT_EQ((*measured)[3].name, "failed");
    EXPECT_EQ((*measured)[3].bytes, 3u);
    EXPECT_TRUE(std::filesystem::exists(root / "sources"));  // a dry run

    auto sources = cache->clean({.sources = true}, false);
    ASSERT_TRUE(sources.has_value()) << sources.error().message;
    ASSERT_EQ(sources->size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(root / "sources"));
    EXPECT_TRUE(std::filesystem::exists(cache->download_path(sha256)));
    EXPECT_EQ(count_entries(cache->tmp()), 0u);

    auto rest = cache->clean({}, false);
    ASSERT_TRUE(rest.has_value()) << rest.error().message;
    EXPECT_EQ(rest->size(), 3u);
    EXPECT_FALSE(std::filesystem::exists(root / "downloads"));
    EXPECT_FALSE(std::filesystem::exists(root / "builds"));
    EXPECT_FALSE(std::filesystem::exists(root / "failed"));
    EXPECT_EQ(read_file(root / "layout").value_or("?"), "1\n");  // the markers stay
    EXPECT_TRUE(std::filesystem::exists(root / "CACHEDIR.TAG"));
    EXPECT_TRUE(cache->clean({}, false)->empty());
}

TEST(cache, clean_removes_git_repositories)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    std::filesystem::path const root = dir.path() / "cache";
    {
        auto cache = cache_store::open(root);
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git).has_value());
    }
    auto cache = cache_store::open(root, {}, cache_access::exclusive);
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    auto cleaned = cache->clean({.sources = true}, false);  // git objects are read-only files
    ASSERT_TRUE(cleaned.has_value()) << cleaned.error().message;
    ASSERT_EQ(cleaned->size(), 2u);
    EXPECT_EQ((*cleaned)[0].name, "git");
    EXPECT_FALSE(std::filesystem::exists(root / "git"));
    EXPECT_FALSE(std::filesystem::exists(root / "sources"));
}

TEST(cache, exclusive_access_waits_for_other_processes)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    auto user = cache_store::open(root);
    ASSERT_TRUE(user.has_value()) << user.error().message;
    auto other = cache_store::open(root);  // shared: no waiting
    ASSERT_TRUE(other.has_value()) << other.error().message;
    other = std::unexpected{error{"closed"}};

    std::atomic<bool> waiting{false};
    std::atomic<bool> opened{false};
    std::thread cleaner{[&] {
        auto cache = cache_store::open(root, {.waiting = [&](std::string const& what) {
            EXPECT_EQ(what, "waiting for other otok processes to finish with the cache");
            waiting = true;
        }}, cache_access::exclusive);
        opened = cache.has_value();
        if (!cache) return;
        // while it has the cache, a new process waits in turn
        std::atomic<bool> second_waiting{false};
        std::thread second{[&] {
            auto s = cache_store::open(root, {.waiting = [&](std::string const& what) {
                EXPECT_EQ(what, "waiting for 'otok clean' to finish");
                second_waiting = true;
            }});
            EXPECT_TRUE(s.has_value());
        }};
        for (int i = 0; i < 500 && !second_waiting; ++i) std::this_thread::sleep_for(std::chrono::milliseconds{10});
        EXPECT_TRUE(second_waiting);
        cache = std::unexpected{error{"closed"}};
        second.join();
    }};
    for (int i = 0; i < 500 && !waiting; ++i) std::this_thread::sleep_for(std::chrono::milliseconds{10});
    EXPECT_TRUE(waiting);
    EXPECT_FALSE(opened);
    user = std::unexpected{error{"closed"}};
    cleaner.join();
    EXPECT_TRUE(opened);
}

namespace {

// Sets the modification time of `path` to `days` days ago.
void age(std::filesystem::path const& path, int days)
{
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - std::chrono::hours{24 * days});
}

void put(std::filesystem::path const& path, std::string const& content)
{
    std::ofstream{path, std::ios::binary} << content;
}

int age_in_days(std::filesystem::path const& path)
{
    auto const d = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(path);
    return static_cast<int>(std::chrono::duration_cast<std::chrono::hours>(d).count() / 24);
}

}

TEST(cache, marks_entries_used)
{
    test::temp_dir dir;
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    std::filesystem::path const entry = cache->root() / "sources" / "archive-x";
    auto const make = [](std::filesystem::path const& staging) -> result<void> {
        std::filesystem::create_directories(staging);
        return {};
    };
    ASSERT_TRUE(cache->ensure(entry, "x", make));

    // a hit renews a time older than a day; a younger one is left alone
    age(entry, 3);
    ASSERT_TRUE(cache->ensure(entry, "x", make));
    EXPECT_EQ(age_in_days(entry), 0);
    std::filesystem::last_write_time(entry, std::filesystem::file_time_type::clock::now() - std::chrono::hours{20});
    auto const before = std::filesystem::last_write_time(entry);
    cache->mark_used(entry);
    EXPECT_EQ(std::filesystem::last_write_time(entry), before);

    // a new entry is used now, whatever time unpacking gave it (an archive's, a commit's)
    std::filesystem::path const unpacked = cache->root() / "sources" / "archive-y";
    ASSERT_TRUE(cache->ensure(unpacked, "y", [](std::filesystem::path const& staging) -> result<void> {
        std::filesystem::create_directories(staging);
        age(staging, 400);
        return {};
    }));
    EXPECT_EQ(age_in_days(unpacked), 0);

    // a file in downloads/ found by fetch
    std::filesystem::path const file = cache->download_path(abc_sha256);
    std::filesystem::create_directories(file.parent_path());
    put(file, "abc");
    age(file, 3);
    cache_download const d{"file:///nowhere/abc", abc_sha256};
    auto fetched = cache->fetch({&d, 1}, {});
    ASSERT_TRUE(fetched[0]) << fetched[0].error().message;
    EXPECT_EQ(age_in_days(file), 0);
}

TEST(cache, collects_unused_entries)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    auto const mkdir = [](std::filesystem::path const& p) {
        std::filesystem::create_directories(p);
        put(p / "file", "12345");
        return p;
    };
    std::vector<std::filesystem::path> old, fresh;
    {
        auto shared = cache_store::open(root);
        ASSERT_TRUE(shared.has_value()) << shared.error().message;
        // collecting needs the cache alone
        EXPECT_FALSE(shared->collect_garbage({}, 30, false));
        EXPECT_FALSE(cache_store::try_open_exclusive(root).value_or(std::nullopt).has_value());
    }
    old.push_back(root / "downloads" / "sha256" / abc_sha256);
    std::filesystem::create_directories(old.back().parent_path());
    put(old.back(), "abc");
    put(root / "downloads" / "sha256" / (abc_sha256 + ".lock"), "");
    old.push_back(mkdir(root / "git" / "0123"));
    old.push_back(mkdir(root / "sources" / "archive-old"));
    fresh.push_back(mkdir(root / "sources" / "archive-new"));
    old.push_back(mkdir(root / "builds" / "a" / "1.0-r1" / "slices" / "k1"));
    old.push_back(mkdir(root / "builds" / "a" / "1.0-r1" / "packages" / "p1"));
    old.push_back(mkdir(root / "builds" / "b" / "2.0-r1" / "slices" / "k2"));
    fresh.push_back(mkdir(root / "builds" / "b" / "2.0-r1" / "slices" / "k3"));
    old.push_back(mkdir(root / "failed" / "a-native-x86_64-20260101-000000"));
    for (auto const& p : old) age(p, 40);
    for (auto const& p : fresh) age(p, 20);

    auto store = cache_store::try_open_exclusive(root);
    ASSERT_TRUE(store.has_value()) << store.error().message;
    ASSERT_TRUE(store->has_value());
    cache_store& cache = **store;
    EXPECT_TRUE(cache_store::garbage_collection_due(root));

    // measured only
    auto dry = cache.collect_garbage({}, 30, true);
    ASSERT_TRUE(dry) << dry.error().message;
    EXPECT_EQ(dry->entries, old.size());
    EXPECT_EQ(dry->bytes, 3u + 5u * (old.size() - 1));
    for (auto const& p : old) EXPECT_TRUE(std::filesystem::exists(p)) << p;
    EXPECT_TRUE(cache_store::garbage_collection_due(root));

    // a selected part only
    auto sources = cache.collect_garbage({.sources = true}, 30, false);
    ASSERT_TRUE(sources) << sources.error().message;
    EXPECT_EQ(sources->entries, 2u);
    EXPECT_FALSE(std::filesystem::exists(root / "git" / "0123"));
    EXPECT_TRUE(std::filesystem::exists(root / "downloads" / "sha256" / abc_sha256));

    auto all = cache.collect_garbage({}, 30, false);
    ASSERT_TRUE(all) << all.error().message;
    EXPECT_EQ(all->entries, old.size() - 2);
    for (auto const& p : old) EXPECT_FALSE(std::filesystem::exists(p)) << p;
    for (auto const& p : fresh) EXPECT_TRUE(std::filesystem::exists(p)) << p;
    EXPECT_FALSE(std::filesystem::exists(root / "downloads" / "sha256" / (abc_sha256 + ".lock")));
    EXPECT_FALSE(std::filesystem::exists(root / "builds" / "a"));  // left empty
    EXPECT_TRUE(std::filesystem::exists(root / "builds" / "b" / "2.0-r1" / "slices"));
    EXPECT_FALSE(cache_store::garbage_collection_due(root));
    age(root / "gc-stamp", 2);
    EXPECT_TRUE(cache_store::garbage_collection_due(root));

    // 0 days: every entry
    auto everything = cache.collect_garbage({}, 0, false);
    ASSERT_TRUE(everything) << everything.error().message;
    EXPECT_EQ(everything->entries, fresh.size());
}

// The shared build cache (cache.md 12): the archive of a slice entry, the descriptors, a directory store.
namespace {

// A slice entry as the builder leaves it, build.log too.
void write_slice_entry(test::temp_dir const& dir, std::string const& key_text)
{
    dir.write("entry/key.txt", key_text);
    dir.write("entry/result.toml", "headers = \"include\"\n");
    dir.write("entry/prefix/include/z.h", "int z;\n");
    dir.write("entry/prefix/lib/libz.a", "!<arch>\n");
    dir.write("entry/licenses/LICENSE", "The license.\n");
    dir.write("entry/build.log", "the log\n");
}

}

TEST(shared_cache, entry_archives_are_the_same_for_the_same_entry)
{
    test::temp_dir dir;
    write_slice_entry(dir, "library = z\n");
    auto first = write_entry_archive(dir.path() / "entry", dir.path() / "1.tar.zst");
    ASSERT_TRUE(first) << first.error().message;
    // later times and another order of creation give the same bytes
    std::filesystem::last_write_time(dir.path() / "entry" / "prefix" / "lib" / "libz.a", std::filesystem::file_time_type::clock::now());
    auto second = write_entry_archive(dir.path() / "entry", dir.path() / "2.tar.zst");
    ASSERT_TRUE(second) << second.error().message;
    EXPECT_EQ(first->sha256, second->sha256);
    EXPECT_EQ(first->size, std::filesystem::file_size(dir.path() / "1.tar.zst"));
    EXPECT_EQ(sha256_file(dir.path() / "1.tar.zst").value_or("?"), first->sha256);

    // what it holds: the entry without build.log, sorted, one time, no owners
    std::vector<std::string> names;
    std::unique_ptr<archive, decltype(&archive_read_free)> in{archive_read_new(), &archive_read_free};
    archive_read_support_filter_zstd(in.get());
    archive_read_support_format_tar(in.get());
    ASSERT_EQ(archive_read_open_filename(in.get(), path_to_utf8(dir.path() / "1.tar.zst").c_str(), 16384), ARCHIVE_OK);
    archive_entry* entry = nullptr;
    while (archive_read_next_header(in.get(), &entry) == ARCHIVE_OK) {
        names.push_back(archive_entry_pathname(entry));
        EXPECT_EQ(archive_entry_mtime(entry), archive_time);
        EXPECT_EQ(archive_entry_uid(entry), 0);
        char const* const owner = archive_entry_uname(entry);
        EXPECT_EQ(std::string{owner ? owner : ""}, "");
        EXPECT_EQ(archive_entry_perm(entry), archive_entry_filetype(entry) == AE_IFDIR ? 0755 : 0644);
    }
    EXPECT_EQ(names, (std::vector<std::string>{"key.txt", "licenses/", "licenses/LICENSE", "prefix/", "prefix/include/", "prefix/include/z.h",
        "prefix/lib/", "prefix/lib/libz.a", "result.toml"}));

    // unpacked again: checked against the key its key.txt hashes to
    auto const key = sha256_hex("library = z\n");
    auto unpacked = unpack_entry_archive(dir.path() / "1.tar.zst", dir.path() / "back", key);
    ASSERT_TRUE(unpacked) << unpacked.error().message;
    EXPECT_EQ(read_file(dir.path() / "back" / "prefix" / "include" / "z.h").value_or("?"), "int z;\n");
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "back" / "build.log"));
    auto wrong = unpack_entry_archive(dir.path() / "1.tar.zst", dir.path() / "wrong", sha256_hex("library = y\n"));
    ASSERT_FALSE(wrong);
    EXPECT_NE(wrong.error().message.find("the key.txt of the archive is not that of the slice"), std::string::npos) << wrong.error().message;
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "wrong"));
}

TEST(shared_cache, descriptors)
{
    entry_descriptor d{std::string(64, 'b'), 42, "ci", "build-07", "0.6.0", "2026-11-24T10:15:00Z"};
    std::string const text = descriptor_text(d);
    EXPECT_EQ(text, "format = 1\narchive = \"" + std::string(64, 'b') + "\"\nsize = 42\npushed-by = \"ci\"\nmachine = \"build-07\"\notok = \"0.6.0\"\n"
        "time = 2026-11-24T10:15:00Z\n");
    auto back = read_descriptor(text + "later = \"a key of a newer otok\"\n", "ac/x");
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(back->archive, d.archive);
    EXPECT_EQ(back->size, 42u);
    EXPECT_EQ(back->pushed_by, "ci");
    EXPECT_EQ(back->machine, "build-07");
    EXPECT_EQ(back->time, "2026-11-24T10:15:00Z");

    auto newer = read_descriptor("format = 3\n", "ac/x");
    ASSERT_FALSE(newer);
    EXPECT_EQ(newer.error().message, "the descriptor ac/x has the format 3, which this otok does not read");

    // an archive cut into parts (cache.md 12.6): format 2, which older otok do not read
    entry_descriptor parted = d;
    parted.parts = {std::string(64, 'c'), std::string(64, 'd')};
    std::string const parted_text = descriptor_text(parted);
    EXPECT_EQ(parted_text, "format = 2\narchive = \"" + std::string(64, 'b') + "\"\nsize = 42\nparts = [\"" + std::string(64, 'c') + "\", \""
        + std::string(64, 'd') + "\"]\npushed-by = \"ci\"\nmachine = \"build-07\"\notok = \"0.6.0\"\ntime = 2026-11-24T10:15:00Z\n");
    auto parts_back = read_descriptor(parted_text, "ac/x");
    ASSERT_TRUE(parts_back) << parts_back.error().message;
    EXPECT_EQ(parts_back->parts, parted.parts);
    auto no_parts = read_descriptor("format = 2\narchive = \"" + std::string(64, 'b') + "\"\nsize = 1\n", "ac/x");
    ASSERT_FALSE(no_parts);
    EXPECT_EQ(no_parts.error().message, "the descriptor ac/x has no 'parts'");
    auto bad_part = read_descriptor("format = 2\narchive = \"" + std::string(64, 'b') + "\"\nsize = 1\nparts = [\"abc\"]\n", "ac/x");
    ASSERT_FALSE(bad_part);
    EXPECT_EQ(bad_part.error().message, "the descriptor ac/x has a part that is not 64 hex digits");
    // format 1 names the archive itself, whatever else it says
    auto whole = read_descriptor(text + "parts = [\"" + std::string(64, 'c') + "\"]\n", "ac/x");
    ASSERT_TRUE(whole) << whole.error().message;
    EXPECT_TRUE(whole->parts.empty());
    auto bad = read_descriptor("format = 1\narchive = \"abc\"\nsize = 1\n", "ac/x");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().message, "the descriptor ac/x has no 'archive' of 64 hex digits");
}

TEST(shared_cache, directory_store)
{
    test::temp_dir dir, root;
    write_slice_entry(dir, "library = z\n");
    std::string const key = sha256_hex("library = z\n");
    std::string const url = file_url(root.path());
    auto store = shared_store::open(url);
    ASSERT_TRUE(store) << store.error().message;
    EXPECT_EQ(store->url(), url);
    auto missing = store->lookup(key);
    ASSERT_TRUE(missing) << missing.error().message;
    EXPECT_FALSE(missing->has_value());

    auto archive = write_entry_archive(dir.path() / "entry", dir.path() / "a.tar.zst");
    ASSERT_TRUE(archive) << archive.error().message;
    entry_descriptor const d = describe_push(*archive, "me");
    EXPECT_EQ(d.otok, std::string{build_info::version});
    auto pushed = store->push(key, dir.path() / "a.tar.zst", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_TRUE(pushed->added);
    EXPECT_TRUE(std::filesystem::exists(root.path() / "cas" / archive->sha256));
    EXPECT_TRUE(std::filesystem::is_empty(root.path() / "tmp"));
    // again: there already, the same contents
    pushed = store->push(key, dir.path() / "a.tar.zst", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_FALSE(pushed->added);
    EXPECT_FALSE(pushed->other.has_value());
    // other contents under the key: told, the first push staying
    entry_descriptor other = d;
    other.archive = std::string(64, 'c');
    dir.write("other.tar.zst", "other");
    pushed = store->push(key, dir.path() / "other.tar.zst", other);
    ASSERT_TRUE(pushed) << pushed.error().message;
    ASSERT_TRUE(pushed->other.has_value());
    EXPECT_EQ(pushed->other->archive, archive->sha256);

    auto found = store->lookup(key);
    ASSERT_TRUE(found && found->has_value());
    EXPECT_EQ((*found)->archive, archive->sha256);
    EXPECT_EQ((*found)->pushed_by, "me");
    auto got = store->download(**found, dir.path() / "got.tar.zst");
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_EQ(sha256_file(dir.path() / "got.tar.zst").value_or("?"), archive->sha256);
    // a damaged archive is not taken
    dir.write("junk", "junk");
    std::filesystem::copy_file(dir.path() / "junk", root.path() / "cas" / archive->sha256, std::filesystem::copy_options::overwrite_existing);
    auto damaged = store->download(**found, dir.path() / "bad.tar.zst");
    ASSERT_FALSE(damaged);
    EXPECT_NE(damaged.error().message.find("does not have the SHA-256 and size its descriptor names"), std::string::npos) << damaged.error().message;
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "bad.tar.zst"));

    // only directories of this machine
    auto none = shared_store::open(file_url(root.path() / "none"));
    ASSERT_FALSE(none);
    EXPECT_NE(none.error().message.find("is not a directory"), std::string::npos) << none.error().message;
}

TEST(shared_cache, file_url_paths)
{
    test::temp_dir dir;
    auto const back = file_url_path(file_url(dir.path() / "a b%"));
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, std::filesystem::absolute(dir.path() / "a b%"));
    EXPECT_EQ(file_url_path("file://localhost/srv/x"), std::optional{path_from_utf8("/srv/x")});
    EXPECT_EQ(file_url_path("file:///C:/dir"), std::optional{path_from_utf8("C:/dir")});
    EXPECT_FALSE(file_url_path("file://host/share").has_value());
    EXPECT_FALSE(file_url_path("file:///a%2").has_value());
    EXPECT_FALSE(file_url_path("https://x/y").has_value());
}

TEST(shared_cache, files_move_once)
{
    test::temp_dir dir;
    dir.write("first", "1");
    dir.write("second", "2");
    auto moved = move_file_if_absent(dir.path() / "first", dir.path() / "name");
    ASSERT_TRUE(moved) << moved.error().message;
    EXPECT_TRUE(*moved);
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "first"));
    moved = move_file_if_absent(dir.path() / "second", dir.path() / "name");
    ASSERT_TRUE(moved) << moved.error().message;
    EXPECT_FALSE(*moved);
    EXPECT_EQ(read_file(dir.path() / "name").value_or("?"), "1");
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "second"));
}

// An HTTP store (cache.md 12.4): GET, HEAD and PUT with If-None-Match: *, the bearer token, a store that fails asked no more
TEST(shared_cache, http_store)
{
    test::temp_dir dir;
    write_slice_entry(dir, "library = z\n");
    std::string const key = sha256_hex("library = z\n");
    test::fake_http_store server{"https://cache.example.com/team", "secret"};
    auto store = shared_store::open("https://cache.example.com/team/", "secret", server.transport());
    ASSERT_TRUE(store) << store.error().message;
    auto missing = store->lookup(key);
    ASSERT_TRUE(missing) << missing.error().message;
    EXPECT_FALSE(missing->has_value());

    auto archive = write_entry_archive(dir.path() / "entry", dir.path() / "a.tar.zst");
    ASSERT_TRUE(archive) << archive.error().message;
    entry_descriptor const d = describe_push(*archive, "me");
    auto pushed = store->push(key, dir.path() / "a.tar.zst", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_TRUE(pushed->added);
    auto files = server.files();
    EXPECT_EQ(files["cas/" + archive->sha256], read_file(dir.path() / "a.tar.zst").value_or("?"));
    EXPECT_EQ(files["ac/" + key], descriptor_text(d));
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "a.tar.zst.ac"));

    // again: pushed by this command, nothing asked or sent; other contents told
    std::size_t const before = server.requests().size();
    pushed = store->push(key, dir.path() / "a.tar.zst", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_FALSE(pushed->added);
    EXPECT_EQ(server.requests().size(), before);
    entry_descriptor other = d;
    other.archive = std::string(64, 'c');
    pushed = store->push(key, dir.path() / "a.tar.zst", other);
    ASSERT_TRUE(pushed && pushed->other.has_value());
    EXPECT_EQ(pushed->other->archive, archive->sha256);

    // an archive there already is not sent again
    std::string const second = sha256_hex("library = y\n");
    pushed = store->push(second, dir.path() / "a.tar.zst", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    auto const requests = server.requests();
    EXPECT_EQ(std::ranges::count(requests, "PUT https://cache.example.com/team/cas/" + archive->sha256), 1);
    EXPECT_EQ(std::ranges::count(requests, "PUT https://cache.example.com/team/ac/" + second), 1);

    auto found = store->lookup(key);
    ASSERT_TRUE(found && found->has_value());
    auto got = store->download(**found, dir.path() / "got.tar.zst");
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_EQ(sha256_file(dir.path() / "got.tar.zst").value_or("?"), archive->sha256);
    server.set("cas/" + archive->sha256, "junk");
    auto damaged = store->download(**found, dir.path() / "bad.tar.zst");
    ASSERT_FALSE(damaged);
    EXPECT_NE(damaged.error().message.find("does not have the SHA-256 and size its descriptor names"), std::string::npos) << damaged.error().message;

    // without the token: refused, and the store asked no more in this command after three failures in a row
    auto anonymous = shared_store::open("https://cache.example.com/team", "", server.transport());
    ASSERT_TRUE(anonymous);
    std::string const refusal = "the build cache 'https://cache.example.com/team': GET ac/" + key + ": HTTP status 401";
    for (int i = 0; i < 2; ++i) {
        auto refused = anonymous->lookup(key);
        ASSERT_FALSE(refused);
        EXPECT_EQ(refused.error().message, refusal);
    }
    auto refused = anonymous->lookup(key);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().message, refusal + "; 3 failures in a row: it is not asked again in this command");
    std::size_t const asked = server.requests().size();
    auto quiet = anonymous->lookup(key);
    ASSERT_TRUE(quiet) << quiet.error().message;
    EXPECT_FALSE(quiet->has_value());
    EXPECT_EQ(server.requests().size(), asked);
    // a server that cannot be reached: the same; the token is in no message
    server.set_failing(true);
    auto unreachable = shared_store::open("https://cache.example.com/team", "secret", server.transport());
    for (int i = 0; i < 3; ++i) {
        auto failed = unreachable->lookup(key);
        ASSERT_FALSE(failed);
        EXPECT_NE(failed.error().message.find("connection refused"), std::string::npos) << failed.error().message;
        EXPECT_EQ(failed.error().message.find("secret"), std::string::npos);
        EXPECT_EQ(failed.error().message.ends_with("; 3 failures in a row: it is not asked again in this command"), i == 2) << failed.error().message;
    }
    // every request of the store tries a refused connection once more (http_call) before it gives up
    EXPECT_EQ(server.requests_without_retry(), 0);
}

// Input archives in a directory store (cache.md 12.5): cas/<sha256> of the file itself, written once, checked when read
TEST(shared_cache, input_archives_in_a_directory_store)
{
    test::temp_dir dir, root;
    dir.write("abc.txt", "abc");
    auto store = shared_store::open(file_url(root.path()));
    ASSERT_TRUE(store) << store.error().message;
    auto missing = store->fetch_file(abc_sha256, dir.path() / "got");
    ASSERT_TRUE(missing) << missing.error().message;
    EXPECT_FALSE(*missing);
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "got"));

    auto added = store->put_file(abc_sha256, dir.path() / "abc.txt");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_TRUE(*added);
    EXPECT_EQ(read_file(root.path() / "cas" / abc_sha256).value_or("?"), "abc");
    EXPECT_TRUE(std::filesystem::is_empty(root.path() / "tmp"));
    added = store->put_file(abc_sha256, dir.path() / "abc.txt");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_FALSE(*added);

    auto found = store->fetch_file(abc_sha256, dir.path() / "got");
    ASSERT_TRUE(found) << found.error().message;
    EXPECT_TRUE(*found);
    EXPECT_EQ(read_file(dir.path() / "got").value_or("?"), "abc");
    // other contents under the name: an error, nothing left
    dir.write("junk", "junk");
    std::filesystem::copy_file(dir.path() / "junk", root.path() / "cas" / abc_sha256, std::filesystem::copy_options::overwrite_existing);
    auto damaged = store->fetch_file(abc_sha256, dir.path() / "bad");
    ASSERT_FALSE(damaged);
    EXPECT_EQ(damaged.error().message, "the build cache '" + file_url(root.path()) + "': cas/" + abc_sha256 + " does not have that SHA-256");
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "bad"));
}

// Input archives in an HTTP store (cache.md 12.4, 12.5): HEAD, then PUT with If-None-Match: * when it is not there
TEST(shared_cache, input_archives_in_an_http_store)
{
    test::temp_dir dir;
    dir.write("abc.txt", "abc");
    test::fake_http_store server{"https://cache.example.com/team", "secret"};
    auto store = shared_store::open("https://cache.example.com/team", "secret", server.transport());
    ASSERT_TRUE(store) << store.error().message;
    auto missing = store->fetch_file(abc_sha256, dir.path() / "got");
    ASSERT_TRUE(missing) << missing.error().message;
    EXPECT_FALSE(*missing);
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "got"));

    auto added = store->put_file(abc_sha256, dir.path() / "abc.txt");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_TRUE(*added);
    EXPECT_EQ(server.files()["cas/" + abc_sha256], "abc");
    added = store->put_file(abc_sha256, dir.path() / "abc.txt");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_FALSE(*added);
    std::string const cas = "https://cache.example.com/team/cas/" + abc_sha256;
    // a miss asks for the descriptor of its parts too (cache.md 12.6)
    std::string const parted = "https://cache.example.com/team/ac/" + parted_input_key(abc_sha256);
    // the second put asks nothing: this command put it there
    EXPECT_EQ(server.requests(), (std::vector<std::string>{"GET " + cas, "GET " + parted, "HEAD " + cas, "PUT " + cas}));

    auto found = store->fetch_file(abc_sha256, dir.path() / "got");
    ASSERT_TRUE(found) << found.error().message;
    EXPECT_TRUE(*found);
    EXPECT_EQ(read_file(dir.path() / "got").value_or("?"), "abc");
    server.set("cas/" + abc_sha256, "junk");
    auto damaged = store->fetch_file(abc_sha256, dir.path() / "bad");
    ASSERT_FALSE(damaged);
    EXPECT_NE(damaged.error().message.find("does not have that SHA-256"), std::string::npos) << damaged.error().message;
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "bad"));

    // a store out of reach: an error each time, not asked again in this command after the third in a row
    server.set_failing(true);
    auto unreachable = shared_store::open("https://cache.example.com/team", "secret", server.transport());
    for (int i = 0; i < 3; ++i) {
        auto failed = unreachable->fetch_file(abc_sha256, dir.path() / "got2");
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().message.find("it is not asked again in this command") != std::string::npos, i == 2) << failed.error().message;
    }
    auto quiet = unreachable->fetch_file(abc_sha256, dir.path() / "got2");
    ASSERT_TRUE(quiet) << quiet.error().message;
    EXPECT_FALSE(*quiet);
}

// Failed pushes (cache.md 12.2): each a warning of its own, the push given up after three in a row, a success counting
// again; reads go on
TEST(shared_cache, pushes_given_up_after_three_failures_in_a_row)
{
    test::temp_dir dir;
    test::fake_http_store server{"https://cache.example.com/team", "secret"};
    auto store = shared_store::open("https://cache.example.com/team", "secret", server.transport());
    ASSERT_TRUE(store) << store.error().message;
    server.set("cas/" + std::string(64, 'a'), "there");
    auto const put = [&](int n) {
        std::string const name = "f" + std::to_string(n);
        dir.write(name, name);
        return store->put_file(sha256_hex(name), dir.path() / name);
    };
    std::string const failure = "the build cache 'https://cache.example.com/team': Recv failure: Connection reset by peer";
    server.set_failing_puts(true);
    for (int n = 0; n < 2; ++n) {
        auto failed = put(n);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().message, failure);
    }
    server.set_failing_puts(false);
    auto added = put(2);
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_TRUE(*added);
    server.set_failing_puts(true);
    for (int n = 3; n < 6; ++n) {
        auto failed = put(n);
        ASSERT_FALSE(failed);
        std::string const expected = failure + (n == 5 ? "; 3 failed pushes in a row: it is not pushed to again in this command" : "");
        EXPECT_EQ(failed.error().message, expected);
    }
    std::size_t const asked = server.requests().size();
    auto given_up = put(6);
    ASSERT_FALSE(given_up);
    EXPECT_EQ(given_up.error().message, "the build cache 'https://cache.example.com/team' is not pushed to again in this command");
    EXPECT_EQ(server.requests().size(), asked);
    // the store is still read
    auto found = store->fetch_file(std::string(64, 'a'), dir.path() / "got");
    ASSERT_FALSE(found);
    EXPECT_NE(found.error().message.find("does not have that SHA-256"), std::string::npos) << found.error().message;
    EXPECT_EQ(server.requests().size(), asked + 1);
}

// One push of a name per command (cache.md 12.3): pushes of one slice at the same moment send it once, and later ones ask nothing
TEST(shared_cache, one_push_of_a_name_per_command)
{
    test::temp_dir dir;
    write_slice_entry(dir, "library = z\n");
    std::string const key = sha256_hex("library = z\n");
    test::fake_http_store server{"https://cache.example.com/team", "secret"};
    auto store = shared_store::open("https://cache.example.com/team", "secret", server.transport());
    ASSERT_TRUE(store) << store.error().message;
    auto archive = write_entry_archive(dir.path() / "entry", dir.path() / "a.tar.zst");
    ASSERT_TRUE(archive) << archive.error().message;
    entry_descriptor const d = describe_push(*archive, "me");
    std::atomic<int> added{0};
    std::vector<std::thread> pushes;
    for (int i = 0; i < 4; ++i) {
        // a copy of the store, as the builds of otok publish have
        pushes.emplace_back([&, copy = *store] {
            auto pushed = copy.push(key, dir.path() / "a.tar.zst", d);
            if (pushed && pushed->added) ++added;
        });
    }
    for (std::thread& t : pushes) t.join();
    EXPECT_EQ(added, 1);
    auto const requests = server.requests();
    std::string const base = "https://cache.example.com/team/";
    EXPECT_EQ(requests, (std::vector<std::string>{"GET " + base + "ac/" + key, "HEAD " + base + "cas/" + archive->sha256,
        "PUT " + base + "cas/" + archive->sha256, "PUT " + base + "ac/" + key}));
    // its descriptor known: a lookup asks nothing either
    auto found = store->lookup(key);
    ASSERT_TRUE(found && found->has_value());
    EXPECT_EQ((*found)->archive, archive->sha256);
    EXPECT_EQ(server.requests().size(), requests.size());
}

namespace {

// 2500 bytes in three parts of 1000 (cache.md 12.6); their SHA-256 from Python's hashlib
std::string const parted_contents = std::string(1000, 'a') + std::string(1000, 'b') + std::string(500, 'c');
std::string const parted_sha256 = "5b0a939ca491d0a52118d3d0f3814d3c65992cc7e54eb08da6979f960b56d93d";
std::vector<std::string> const parted_parts = {"41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3",
    "f6f118e120e52be0bd0cfdf2794cd12c07686cc871235ac2f11459378e6d235b", "7c6f8c01dedcb774f794755b54de21d9f6cfe53ee742a4f0d43edc339831acbb"};
// the SHA-256 of "parts:<parted_sha256>"
std::string const parted_input = "7bf0776ca4e492c6351dfc63194aa43a2a5c866494c733bdfe4b7ec1b874be27";

}

// Archives larger than the part size cut into parts in cas/, named by a descriptor of format 2 (cache.md 12.6): a directory store
TEST(shared_cache, parts_in_a_directory_store)
{
    test::temp_dir dir, root;
    dir.write("big", parted_contents);
    std::string const key(64, 'e');
    std::string const url = file_url(root.path());
    auto store = shared_store::open(url, "", {}, {}, 1000);
    ASSERT_TRUE(store) << store.error().message;
    entry_descriptor const d = describe_push(archive_written{parted_sha256, 2500}, "me");
    auto pushed = store->push(key, dir.path() / "big", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_TRUE(pushed->added);
    EXPECT_FALSE(std::filesystem::exists(root.path() / "cas" / parted_sha256));
    EXPECT_EQ(read_file(root.path() / "cas" / parted_parts[0]).value_or("?"), std::string(1000, 'a'));
    EXPECT_EQ(read_file(root.path() / "cas" / parted_parts[2]).value_or("?"), std::string(500, 'c'));
    EXPECT_TRUE(std::filesystem::is_empty(root.path() / "tmp"));
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "big.part"));

    // read by any store of this otok, whatever its own part size
    auto reader = shared_store::open(url);
    auto found = reader->lookup(key);
    ASSERT_TRUE(found && found->has_value());
    EXPECT_EQ((*found)->archive, parted_sha256);
    EXPECT_EQ((*found)->parts, parted_parts);
    auto got = reader->download(**found, dir.path() / "got");
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_EQ(read_file(dir.path() / "got").value_or("?"), parted_contents);
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "got.part"));

    // a part gone (pruned): an error, nothing left
    std::filesystem::remove(root.path() / "cas" / parted_parts[1]);
    auto missing = reader->download(**found, dir.path() / "bad");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().message, "the build cache '" + url + "': cas/" + parted_parts[1] + ", a part of cas/" + parted_sha256 + ", is missing");
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "bad"));

    // as large as a part: whole
    test::temp_dir small_root;
    auto small = shared_store::open(file_url(small_root.path()), "", {}, {}, 2500);
    pushed = small->push(key, dir.path() / "big", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_EQ(read_file(small_root.path() / "cas" / parted_sha256).value_or("?"), parted_contents);
    EXPECT_EQ(read_file(small_root.path() / "ac" / key).value_or("?"), descriptor_text(d));
}

// The same over HTTP (cache.md 12.4, 12.6): each part a PUT of its own, the descriptor last; a part missing leaves the store asked
TEST(shared_cache, parts_in_an_http_store)
{
    test::temp_dir dir;
    dir.write("big", parted_contents);
    std::string const key(64, 'e');
    test::fake_http_store server{"https://cache.example.com/team", "secret"};
    auto store = shared_store::open("https://cache.example.com/team", "secret", server.transport(), {}, 1000);
    ASSERT_TRUE(store) << store.error().message;
    entry_descriptor const d = describe_push(archive_written{parted_sha256, 2500}, "me");
    auto pushed = store->push(key, dir.path() / "big", d);
    ASSERT_TRUE(pushed) << pushed.error().message;
    EXPECT_TRUE(pushed->added);
    std::string const base = "https://cache.example.com/team/";
    std::vector<std::string> expected{"GET " + base + "ac/" + key};
    for (std::string const& part : parted_parts) {
        expected.push_back("HEAD " + base + "cas/" + part);
        expected.push_back("PUT " + base + "cas/" + part);
    }
    expected.push_back("PUT " + base + "ac/" + key);
    EXPECT_EQ(server.requests(), expected);
    auto files = server.files();
    EXPECT_EQ(files.count("cas/" + parted_sha256), 0u);
    EXPECT_EQ(files["cas/" + parted_parts[1]], std::string(1000, 'b'));
    entry_descriptor sent = d;
    sent.parts = parted_parts;
    EXPECT_EQ(files["ac/" + key], descriptor_text(sent));

    auto found = store->lookup(key);
    ASSERT_TRUE(found && found->has_value());
    auto got = store->download(**found, dir.path() / "got");
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_EQ(read_file(dir.path() / "got").value_or("?"), parted_contents);

    // a part damaged: the whole is checked
    server.set("cas/" + parted_parts[2], std::string(500, 'x'));
    auto damaged = store->download(**found, dir.path() / "bad");
    ASSERT_FALSE(damaged);
    EXPECT_NE(damaged.error().message.find("does not have the SHA-256 and size its descriptor names"), std::string::npos) << damaged.error().message;
    // a part missing: an error, and the store is still asked
    server.remove("cas/" + parted_parts[2]);
    auto missing = store->download(**found, dir.path() / "bad");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().message, "the build cache 'https://cache.example.com/team': cas/" + parted_parts[2] + ", a part of cas/" + parted_sha256
        + ", is missing");
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "bad"));
    auto again = store->lookup(key);
    ASSERT_TRUE(again && again->has_value());
}

// Input archives larger than the part size: parts and a descriptor ac/<SHA-256 of "parts:<sha256>"> (cache.md 12.5, 12.6)
TEST(shared_cache, input_archives_in_parts)
{
    test::temp_dir dir, root, tmp;
    dir.write("big", parted_contents);
    EXPECT_EQ(parted_input_key(parted_sha256), parted_input);

    // a directory store
    std::string const url = file_url(root.path());
    auto store = shared_store::open(url, "", {}, {}, 1000);
    auto added = store->put_file(parted_sha256, dir.path() / "big", tmp.path(), "me");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_TRUE(*added);
    EXPECT_FALSE(std::filesystem::exists(root.path() / "cas" / parted_sha256));
    EXPECT_TRUE(std::filesystem::exists(root.path() / "cas" / parted_parts[0]));
    EXPECT_TRUE(std::filesystem::exists(root.path() / "ac" / parted_input));
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path()));
    added = store->put_file(parted_sha256, dir.path() / "big", tmp.path(), "me");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_FALSE(*added);
    auto reader = shared_store::open(url);
    auto found = reader->fetch_file(parted_sha256, dir.path() / "got");
    ASSERT_TRUE(found) << found.error().message;
    EXPECT_TRUE(*found);
    EXPECT_EQ(read_file(dir.path() / "got").value_or("?"), parted_contents);

    // an HTTP store
    test::fake_http_store server{"https://cache.example.com/team"};
    auto http = shared_store::open("https://cache.example.com/team", "", server.transport(), {}, 1000);
    added = http->put_file(parted_sha256, dir.path() / "big", tmp.path(), "me");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_TRUE(*added);
    auto files = server.files();
    EXPECT_EQ(files.count("cas/" + parted_sha256), 0u);
    EXPECT_EQ(files["cas/" + parted_parts[2]], std::string(500, 'c'));
    auto d = read_descriptor(files["ac/" + parted_input], "ac/x");
    ASSERT_TRUE(d) << d.error().message;
    EXPECT_EQ(d->archive, parted_sha256);
    EXPECT_EQ(d->size, 2500u);
    EXPECT_EQ(d->parts, parted_parts);
    EXPECT_EQ(d->pushed_by, "me");
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path()));
    auto fetched = http->fetch_file(parted_sha256, dir.path() / "got2");
    ASSERT_TRUE(fetched) << fetched.error().message;
    EXPECT_TRUE(*fetched);
    EXPECT_EQ(read_file(dir.path() / "got2").value_or("?"), parted_contents);

    // there whole, pushed by a machine that does not cut: nothing sent
    test::fake_http_store whole{"https://whole.example.com"};
    whole.set("cas/" + parted_sha256, parted_contents);
    auto cutting = shared_store::open("https://whole.example.com", "", whole.transport(), {}, 1000);
    added = cutting->put_file(parted_sha256, dir.path() / "big", tmp.path(), "me");
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_FALSE(*added);
    EXPECT_EQ(whole.files().size(), 1u);

    // a descriptor naming another archive: an error
    whole.remove("cas/" + parted_sha256);
    auto plain = shared_store::open("https://whole.example.com", "", whole.transport());
    whole.set("ac/" + parted_input, "format = 2\narchive = \"" + abc_sha256 + "\"\nsize = 3\nparts = [\"" + parted_parts[0] + "\"]\n");
    auto wrong = plain->fetch_file(parted_sha256, dir.path() / "got3");
    ASSERT_FALSE(wrong);
    EXPECT_EQ(wrong.error().message, "the build cache 'https://whole.example.com': ac/" + parted_input + " does not name the parts of cas/" + parted_sha256);
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "got3"));
}

// The stores of the build cache as locations of input archives (cache.md 3.1, 12.5): after the machine's mirrors, before the
// recipe's own locations; the archives downloaded elsewhere pushed to those with `push`
TEST(cache, takes_input_archives_from_build_cache_stores)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    dir.write("assets/" + abc_sha256, "abc");
    std::filesystem::create_directories(dir.path() / "store");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    std::string const gone = file_url(dir.path() / "gone" / "abc.txt");
    std::string const store_url = file_url(dir.path() / "store");
    auto store = shared_store::open(store_url);
    ASSERT_TRUE(store) << store.error().message;
    std::vector<std::string> fetching, warnings;
    auto const fresh = [&](std::string const& name) {
        fetching.clear();
        warnings.clear();
        return cache_store::open(dir.path() / name, {.fetching = [&](std::string const& what) { fetching.push_back(what); },
                                                     .warning = [&](std::string const& what) { warnings.push_back(what); }});
    };

    {
        // a file: URL of this machine is pushed only with push-local
        auto cache = fresh("cache-local");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
        upload_report const report = cache->finish_uploads();
        EXPECT_TRUE(report.pushed.empty());
        EXPECT_TRUE(report.warnings.empty());
        EXPECT_FALSE(std::filesystem::exists(dir.path() / "store" / "cas" / abc_sha256));
    }
    {
        // the store does not have it: the recipe's url, then the upload
        auto cache = fresh("cache-push");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + url});
        upload_report const report = cache->finish_uploads();
        EXPECT_EQ(report.pushed, std::vector<std::string>{"pushed " + url + " to '" + store_url + "'"});
        EXPECT_TRUE(report.warnings.empty());
        EXPECT_EQ(read_file(dir.path() / "store" / "cas" / abc_sha256).value_or("?"), "abc");
    }
    {
        // another machine: from the store, its url never asked
        auto cache = fresh("cache-take");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}});
        auto r = cache->fetch(std::vector<cache_download>{{gone, abc_sha256}}, {});
        ASSERT_TRUE(r[0].has_value()) << r[0].error().message;
        EXPECT_EQ(read_file(*r[0]).value_or("?"), "abc");
        EXPECT_EQ(fetching, std::vector<std::string>{"taken " + gone + " from the build cache '" + store_url + "'"});
        EXPECT_TRUE(cache->finish_uploads().pushed.empty());  // taken from a store: not pushed again
        EXPECT_EQ(count_entries(cache->tmp()), 0u);
    }
    {
        // the machine's mirrors before the stores
        auto cache = fresh("cache-mirror");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({.machine = {{file_url(dir.path() / "assets") + "/{sha256}"}, {}, false}});
        cache->set_source_stores({{*store, false, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{gone, abc_sha256}}, {})[0].has_value());
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + file_url(dir.path() / "assets" / abc_sha256)});
    }
    {
        // the machine's mirrors-only keeps the stores, which are the machine's
        auto cache = fresh("cache-only");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_mirrors({.machine = {{}, {}, true}});
        cache->set_source_stores({{*store, false, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{gone, abc_sha256}}, {})[0].has_value());
    }
    {
        // a request that may not come from the stores (the source of a recipe otok publish publishes)
        auto cache = fresh("cache-published");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        cache_download d{gone, abc_sha256};
        d.from_stores = false;
        auto r = cache->fetch(std::vector<cache_download>{d}, {});
        ASSERT_FALSE(r[0].has_value());
        EXPECT_EQ(r[0].error().message.find("the build cache"), std::string::npos) << r[0].error().message;
    }
    {
        // ... unless the store has publish-sources
        auto cache = fresh("cache-publish-sources");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false, true}});
        cache_download d{gone, abc_sha256};
        d.from_stores = false;
        auto r = cache->fetch(std::vector<cache_download>{d}, {});
        ASSERT_TRUE(r[0].has_value()) << r[0].error().message;
        EXPECT_EQ(fetching, std::vector<std::string>{"taken " + gone + " from the build cache '" + store_url + "'"});
    }
    {
        // a miss is named among the locations tried
        auto cache = fresh("cache-miss");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        std::string const other(64, '3');
        auto r = cache->fetch(std::vector<cache_download>{{gone, other}}, {});
        ASSERT_FALSE(r[0].has_value());
        EXPECT_NE(r[0].error().message.find("\n  the build cache '" + store_url + "' does not have it"), std::string::npos) << r[0].error().message;
        EXPECT_TRUE(warnings.empty());
    }
    {
        // a store out of reach: a warning, the next location
        test::fake_http_store server{"https://cache.example.com/team"};
        server.set_failing(true);
        auto http = shared_store::open("https://cache.example.com/team", "", server.transport());
        ASSERT_TRUE(http) << http.error().message;
        auto cache = fresh("cache-unreachable");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*http, true, false}});
        ASSERT_TRUE(cache->fetch(std::vector<cache_download>{{url, abc_sha256}}, {})[0].has_value());
        ASSERT_EQ(warnings.size(), 1u);
        EXPECT_NE(warnings[0].find("the build cache 'https://cache.example.com/team'"), std::string::npos) << warnings[0];
        EXPECT_EQ(fetching, std::vector<std::string>{"downloading " + url});
    }
}

// otok cache push of input archives (cache.md 12.5): the files the cache holds, to the stores given
TEST(cache, pushes_input_archives)
{
    test::temp_dir dir;
    dir.write("upstream/abc.txt", "abc");
    std::filesystem::create_directories(dir.path() / "store");
    std::string const url = file_url(dir.path() / "upstream" / "abc.txt");
    std::string const store_url = file_url(dir.path() / "store");
    auto store = shared_store::open(store_url);
    ASSERT_TRUE(store) << store.error().message;
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    std::vector<cache_download> const downloads{{url, abc_sha256}, {url, std::string(64, '3')}};
    ASSERT_TRUE(cache->fetch(std::span{downloads}.first(1), {})[0].has_value());
    std::vector<source_store> const local{{*store, true, false}}, everything{{*store, true, true}};
    EXPECT_TRUE(cache->push_downloads(downloads, local).empty());  // a file of this machine
    auto pushed = cache->push_downloads(downloads, everything);
    ASSERT_EQ(pushed.size(), 1u);  // what the cache does not hold is left
    ASSERT_TRUE(pushed[0]) << pushed[0].error().message;
    EXPECT_EQ(*pushed[0], "pushed " + url + " to '" + store_url + "'");
    pushed = cache->push_downloads(downloads, everything);
    ASSERT_EQ(pushed.size(), 1u);
    ASSERT_TRUE(pushed[0]) << pushed[0].error().message;
    EXPECT_EQ(*pushed[0], "");
}

// an index read through git (decision 184): the stores of the build cache are neither given its commit nor asked for it
TEST(cache, keeps_an_index_out_of_build_cache_stores)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    std::filesystem::create_directories(dir.path() / "store");
    std::string const store_url = file_url(dir.path() / "store");
    auto store = shared_store::open(store_url);
    ASSERT_TRUE(store) << store.error().message;
    auto const descriptors = [&] {
        std::error_code ec;
        return std::filesystem::exists(dir.path() / "store" / "ac", ec)
            ? std::distance(std::filesystem::directory_iterator{dir.path() / "store" / "ac"}, std::filesystem::directory_iterator{})
            : 0;
    };
    {
        auto cache = cache_store::open(dir.path() / "cache-index");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}});
        ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git, {}, true, false).has_value());
        EXPECT_TRUE(cache->finish_uploads().pushed.empty());
        EXPECT_EQ(descriptors(), 0);
    }
    {
        // the same commit as an input: pushed
        auto cache = cache_store::open(dir.path() / "cache-input");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}});
        ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git).has_value());
        EXPECT_EQ(cache->finish_uploads().pushed.size(), 1u);
    }
    // upstream gone: the store holds the commit, but an index is not taken from it
    std::filesystem::rename(dir.path() / "lib", dir.path() / "lib.away");
    auto cache = cache_store::open(dir.path() / "cache-away");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    cache->set_source_stores({{*store, true, true}});
    EXPECT_FALSE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git, {}, true, false).has_value());
    EXPECT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git).has_value());
}

// git commits in the stores of the build cache (cache.md 4, 12.5): the pack of the commit alone, pushed after a fetch, taken by
// another machine without the repository, its objects checked by git; submodules each by its own commit
TEST(cache, takes_git_commits_from_build_cache_stores)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    std::string const later = git_in(*git, dir.path() / "lib", {"rev-parse", "HEAD"});
    std::filesystem::create_directories(dir.path() / "store");
    std::string const store_url = file_url(dir.path() / "store");
    auto store = shared_store::open(store_url);
    ASSERT_TRUE(store) << store.error().message;
    std::vector<std::string> fetching, warnings;
    auto const fresh = [&](std::string const& name) {
        fetching.clear();
        warnings.clear();
        return cache_store::open(dir.path() / name, {.fetching = [&](std::string const& what) { fetching.push_back(what); },
                                                     .warning = [&](std::string const& what) { warnings.push_back(what); }});
    };
    // what the packs left in tmp/: nothing but the git log the cache keeps there
    auto const leftovers = [](cache_store const& cache) {
        std::size_t n = 0;
        for (auto const& e : std::filesystem::directory_iterator{cache.tmp()}) n += e.path().filename() != "git.log";
        return n;
    };
    auto const descriptors = [&] {
        std::error_code ec;
        return std::filesystem::exists(dir.path() / "store" / "ac", ec)
            ? std::distance(std::filesystem::directory_iterator{dir.path() / "store" / "ac"}, std::filesystem::directory_iterator{})
            : 0;
    };

    {
        // a repository of this machine: pushed only with push-local
        auto cache = fresh("cache-local");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, false}});
        ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git).has_value());
        EXPECT_TRUE(cache->finish_uploads().pushed.empty());
        EXPECT_EQ(descriptors(), 0);
    }
    {
        auto cache = fresh("cache-push");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}}, "me");
        auto tree = cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        upload_report const report = cache->finish_uploads();
        EXPECT_TRUE(report.warnings.empty()) << report.warnings.front();
        ASSERT_EQ(report.pushed.size(), 2u);  // the superproject's commit and the submodule's
        EXPECT_NE(std::ranges::find(report.pushed, "pushed " + r.lib_url + " (" + r.lib_commit + ") to '" + store_url + "'"), report.pushed.end());
        EXPECT_EQ(descriptors(), 2);
        auto d = store->lookup(sha256_hex("git-commit:" + r.lib_commit));
        ASSERT_TRUE(d && d->has_value());
        EXPECT_EQ((*d)->pushed_by, "me");
        EXPECT_EQ(leftovers(*cache), 0u);
        // a later commit of the same repository, pushed too
        ASSERT_TRUE(cache->git_tree(r.lib_url, later, {}, false, *git).has_value());
        EXPECT_EQ(cache->finish_uploads().pushed.size(), 1u);
    }

    // the upstream repositories gone: another machine takes both commits from the store
    std::filesystem::rename(dir.path() / "lib", dir.path() / "lib.away");
    std::filesystem::rename(dir.path() / "sub", dir.path() / "sub.away");
    {
        auto cache = fresh("cache-take");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, true, true}});
        auto tree = cache->git_tree(r.lib_url, r.lib_commit, {}, true, *git);
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(read_file(*tree / "crlf.txt").value_or("?"), "a\nb\n");
        EXPECT_EQ(read_file(*tree / "deps" / "sub" / "include" / "sub.h").value_or("?"), "int sub;\n");
        ASSERT_FALSE(fetching.empty());
        EXPECT_EQ(fetching.front(), "taken " + r.lib_url + " (" + r.lib_commit + ") from the build cache '" + store_url + "'");
        EXPECT_TRUE(warnings.empty());
        EXPECT_TRUE(cache->finish_uploads().pushed.empty());  // taken from a store: not pushed again
        // the commit alone, no history: the later commit holds the first as its parent, which is not there
        auto later_tree = cache->git_tree(r.lib_url, later, {}, false, *git);
        ASSERT_TRUE(later_tree.has_value()) << later_tree.error().message;
        EXPECT_EQ(read_file(*later_tree / "second.txt").value_or("?"), "2\n");
        EXPECT_EQ(leftovers(*cache), 0u);
    }
    {
        // a directory of a commit for something named (a recipe tree): the notice names it, then the repository
        auto cache = fresh("cache-named");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        auto tree = cache->git_directory(r.lib_url, r.lib_commit, {}, "deps", *git, {}, true, "the recipe lib 1.0 (r1)");
        ASSERT_TRUE(tree.has_value()) << tree.error().message;
        EXPECT_EQ(fetching, (std::vector<std::string>{"taken the recipe lib 1.0 (r1) from the build cache '" + store_url + "' (" + r.lib_url + " "
            + r.lib_commit + ")"}));
    }
    {
        // not for an input that may not come from the stores, unless the store has publish-sources
        auto cache = fresh("cache-published");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        auto refused = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git, {}, false);
        ASSERT_FALSE(refused.has_value());
        EXPECT_EQ(refused.error().message.find("the build cache"), std::string::npos) << refused.error().message;
        cache->set_source_stores({{*store, false, false, true}});
        EXPECT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git, {}, false).has_value());
    }
    {
        // a descriptor naming the pack of another commit: refused with a warning, never taken
        std::filesystem::copy_file(dir.path() / "store" / "ac" / sha256_hex("git-commit:" + later),
            dir.path() / "store" / "ac" / sha256_hex("git-commit:" + r.lib_commit), std::filesystem::copy_options::overwrite_existing);
        auto cache = fresh("cache-wrong");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        auto wrong = cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git);
        ASSERT_FALSE(wrong.has_value());
        ASSERT_EQ(warnings.size(), 1u);
        EXPECT_NE(warnings[0].find("the pack of commit " + r.lib_commit), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find("does not hold the commit"), std::string::npos) << warnings[0];
        EXPECT_NE(wrong.error().message.find("no location of " + r.lib_url + " gave commit " + r.lib_commit), std::string::npos)
            << wrong.error().message;
        EXPECT_EQ(leftovers(*cache), 0u);
    }
    {
        // a damaged pack: refused by its hash
        auto d = store->lookup(sha256_hex("git-commit:" + later));
        ASSERT_TRUE(d && d->has_value());
        ASSERT_TRUE(write_file_atomic(dir.path() / "store" / "cas" / (*d)->archive, "junk"));
        auto cache = fresh("cache-damaged");
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
        cache->set_source_stores({{*store, false, false}});
        ASSERT_FALSE(cache->git_tree(r.lib_url, later, {}, false, *git).has_value());
        ASSERT_EQ(warnings.size(), 1u);
        EXPECT_NE(warnings[0].find("does not have the SHA-256 and size its descriptor names"), std::string::npos) << warnings[0];
    }
    std::filesystem::rename(dir.path() / "lib.away", dir.path() / "lib");
    std::filesystem::rename(dir.path() / "sub.away", dir.path() / "sub");
}

// otok cache push of git commits (cache.md 12.5): the commits the cache holds
TEST(cache, pushes_git_commits)
{
    auto git = test::find_test_git();
    if (!git) GTEST_SKIP() << "git is not installed";
    test::temp_dir dir;
    repositories const r = make_repositories(*git, dir);
    std::filesystem::create_directories(dir.path() / "store");
    std::string const store_url = file_url(dir.path() / "store");
    auto store = shared_store::open(store_url);
    ASSERT_TRUE(store) << store.error().message;
    auto cache = cache_store::open(dir.path() / "cache");
    ASSERT_TRUE(cache.has_value()) << cache.error().message;
    ASSERT_TRUE(cache->git_tree(r.lib_url, r.lib_commit, {}, false, *git).has_value());
    std::vector<std::pair<std::string, std::string>> const commits{{r.lib_url, r.lib_commit}, {r.lib_url, std::string(40, 'a')}};
    std::vector<source_store> const local{{*store, true, false}}, everything{{*store, true, true}};
    EXPECT_TRUE(cache->push_commits(commits, *git, local).empty());
    auto pushed = cache->push_commits(commits, *git, everything);
    ASSERT_EQ(pushed.size(), 1u);  // a commit the cache does not hold is left
    ASSERT_TRUE(pushed[0]) << pushed[0].error().message;
    EXPECT_EQ(*pushed[0], "pushed " + r.lib_url + " (" + r.lib_commit + ") to '" + store_url + "'");
    pushed = cache->push_commits(commits, *git, everything);
    ASSERT_EQ(pushed.size(), 1u);
    ASSERT_TRUE(pushed[0]) << pushed[0].error().message;
    EXPECT_EQ(*pushed[0], "");
}

#ifdef _WIN32

namespace {

// The Low label a process of an AppContainer leaves on what it makes (decision 181).
bool set_low_label(std::filesystem::path const& file)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    PACL sacl = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    bool const ok = ::GetSecurityDescriptorSacl(descriptor, &present, &sacl, &defaulted)
                    && ::SetNamedSecurityInfoW(const_cast<wchar_t*>(file.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                           nullptr, sacl) == ERROR_SUCCESS;
    ::LocalFree(descriptor);
    return ok;
}

bool has_low_label(std::filesystem::path const& file)
{
    PACL sacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &sacl, &descriptor) != ERROR_SUCCESS) {
        return false;
    }
    bool low = false;
    for (DWORD i = 0; sacl && i < sacl->AceCount; ++i) {
        ACE_HEADER* ace = nullptr;
        if (!::GetAce(sacl, i, reinterpret_cast<LPVOID*>(&ace)) || ace->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
        auto const sid = static_cast<PSID>(&reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace)->SidStart);
        low = *::GetSidSubAuthority(sid, *::GetSidSubAuthorityCount(sid) - 1u) < SECURITY_MANDATORY_MEDIUM_RID;
    }
    ::LocalFree(descriptor);
    return low;
}

}

// decision 181: the programs of slices and dev slices that an earlier otok built in the AppContainer lose its Low label
// when the cache is opened, once (`labels-cleared`); libraries and other files keep theirs
TEST(cache, clears_the_low_labels_of_programs_once)
{
    test::temp_dir dir;
    std::filesystem::path const root = dir.path() / "cache";
    std::filesystem::path const child = path_from_utf8(OTOK_TEST_CHILD);
    std::filesystem::path const prefix = root / "builds" / "tool" / "1.0-r1" / "slices" / "0123" / "prefix";
    std::filesystem::path const dev_prefix = root / "dev" / "project" / "tool-native" / "prefix";
    std::filesystem::path const program = prefix / "bin" / "tool.exe";
    std::filesystem::path const dev_program = dev_prefix / "bin" / "tool.exe";
    std::filesystem::path const text = prefix / "share" / "notes.txt";
    for (auto const& p : {program, dev_program, text}) std::filesystem::create_directories(p.parent_path());
    std::filesystem::copy_file(child, program);
    std::filesystem::copy_file(child, dev_program);
    dir.write("cache/builds/tool/1.0-r1/slices/0123/prefix/share/notes.txt", "notes\n");
    dir.write("cache/layout", "1\n");
    // a library: a DLL of the build directory, otok's own
    std::filesystem::path const library = prefix / "bin" / "tool.dll";
    std::filesystem::path const built_dll = child.parent_path() / "otok-sandbox.dll";
    bool const with_library = std::filesystem::exists(built_dll);
    if (with_library) std::filesystem::copy_file(built_dll, library);
    for (auto const& p : {program, dev_program, text}) ASSERT_TRUE(set_low_label(p)) << path_to_utf8(p);
    if (with_library) ASSERT_TRUE(set_low_label(library));
    ASSERT_TRUE(has_low_label(program));
    {
        auto cache = cache_store::open(root);
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
    }
    EXPECT_FALSE(has_low_label(program));
    EXPECT_FALSE(has_low_label(dev_program));
    EXPECT_TRUE(has_low_label(text));
    if (with_library) EXPECT_TRUE(has_low_label(library));
    EXPECT_TRUE(std::filesystem::exists(root / "labels-cleared"));
    // once: a program labelled afterwards keeps it
    ASSERT_TRUE(set_low_label(program));
    {
        auto cache = cache_store::open(root);
        ASSERT_TRUE(cache.has_value()) << cache.error().message;
    }
    EXPECT_TRUE(has_low_label(program));
}

#endif
