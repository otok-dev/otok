// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#include "otok/builder/builder.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#include <toml++/toml.hpp>

#include "otok/builder/dev_tree.hpp"
#include "otok/core/binary.hpp"
#include "otok/core/environment.hpp"
#include "otok/core/file_lock.hpp"
#include "otok/core/executor.hpp"
#include "otok/core/fs.hpp"
#include "otok/core/sha256.hpp"
#include "otok/core/process.hpp"
#include "otok/core/sandbox.hpp"
#include "otok/core/tree_hash.hpp"
#include "otok/core/virtual_drives.hpp"
#include "otok/resolver/options.hpp"

namespace otok {

namespace fs = std::filesystem;

namespace {

// Bumped when the meaning of a key changes, or when otok changes what it gives builds (cache-key.md 2).
constexpr char const* key_format = "1";
constexpr char const* toolchain_profile_version = "14";  // 2: -DNDEBUG, /MD, -ffile-prefix-map; 3: /Z7, @rpath install names; 4: CMake MSVC settings; 5: $ORIGIN in RUNPATH; 6: --build of configure; 7: relocated .pc files; 8: the windows target's -fuse-ld, -Wno-register; 9: the native target's clean environment and CMake searches; 10: CMake's OBJC, OBJCXX and ASM flags; 11: the static archives inside dynamic slices hidden, -fPIC on Linux; 12: the GNU dialects of the C and C++ standards (-std=gnu11, -std=gnu++17); 13: reproducible MSVC builds (/Brepro, /pathmap, _LINK_); 14: the system directories hidden but for the base programs (decision 176)

// 1980-01-01, the earliest time zip archives can store (build-lua-api.md 5).
constexpr char const* source_date_epoch = "315532800";

std::string slashed(fs::path const& p)
{
    return path_to_utf8(p.generic_u8string());
}

std::string relative_to(fs::path const& p, fs::path const& base)
{
    return slashed(p.lexically_relative(base));
}

std::string toml_string(std::string const& s)
{
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

// Sets a variable of a process environment; on Windows names are case-insensitive, so a differently
// spelled one is replaced.
void set_variable(env_vars& env, std::string const& name, std::string const& value)
{
#ifdef _WIN32
    std::erase_if(env, [&](auto const& v) {
        return v.first.size() == name.size() && std::ranges::equal(v.first, name, [](char a, char b) { return std::tolower(a) == std::tolower(b); });
    });
#endif
    env[name] = value;
}

// Removes a variable of a process environment, however it is spelled on Windows.
void remove_variable(env_vars& env, std::string const& name)
{
    std::erase_if(env, [&](auto const& v) {
#ifdef _WIN32
        return v.first.size() == name.size() && std::ranges::equal(v.first, name, [](char a, char b) { return std::tolower(a) == std::tolower(b); });
#else
        return v.first == name;
#endif
    });
}

#ifdef _WIN32
constexpr char path_list_separator = ';';
#else
constexpr char path_list_separator = ':';
#endif

// The file of `<work>/bin` where the scripts of the machine's programs a slice does not declare record their calls
// (docs/PLAN.md decision 160).
constexpr char const* undeclared_record = ".undeclared";

#ifndef _WIN32
// Puts a directory first in PATH.
void prepend_to_path(env_vars& env, fs::path const& dir)
{
    std::string& path = env["PATH"];
    path = path_to_utf8(dir) + (path.empty() ? "" : std::string(1, path_list_separator) + path);
}
#endif

// A word of a POSIX shell script, in single quotes.
std::string shell_word(std::string_view text)
{
    std::string out = "'";
    for (char c : text) out += c == '\'' ? std::string{"'\\''"} : std::string(1, c);
    return out + "'";
}

// Adds a directory to the end of PATH, unless it is in it already.
void append_to_path(env_vars& env, fs::path const& dir)
{
    std::string const added = path_to_utf8(dir);
    auto it = env.find("PATH");
#ifdef _WIN32
    for (auto v = env.begin(); v != env.end() && it == env.end(); ++v) {
        if (v->first.size() == 4 && std::ranges::equal(v->first, std::string_view{"PATH"}, [](char a, char b) { return std::toupper(a) == b; })) it = v;
    }
#endif
    if (it == env.end()) it = env.emplace("PATH", "").first;
    std::string_view rest = it->second;
    while (!rest.empty()) {
        std::size_t const end = std::min(rest.find(path_list_separator), rest.size());
        if (rest.substr(0, end) == added) return;
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    it->second += (it->second.empty() ? "" : std::string(1, path_list_separator)) + added;
}

// The last lines of a log, for messages.
std::string log_tail(fs::path const& log, std::size_t lines)
{
    std::string const text = read_file(log).value_or("");
    std::size_t pos = text.size();
    if (pos > 0 && text.back() == '\n') --pos;
    for (std::size_t n = 0; n < lines && pos > 0; ++n) {
        pos = text.rfind('\n', pos - 1);
        if (pos == std::string::npos) return text;
    }
    return text.substr(pos == 0 ? 0 : pos + 1);
}

// A hint for a failed build from its log: what the user can do about a cause otok recognizes; empty: none.
std::string failure_hint(fs::path const& log, [[maybe_unused]] std::span<std::string const> hidden_directories)
{
    std::string const text = read_file(log).value_or("");
    // Windows makes symbolic links only for administrators and with Developer Mode on: a build making them fails
    // elsewhere with ERROR_PRIVILEGE_NOT_HELD
    for (std::string const& refusal : symbolic_link_refusals()) {
        if (text.find(refusal) != std::string::npos) {
            return "hint: the build was refused a privilege, most likely that of making a symbolic link, which Windows grants with "
                   "Developer Mode on (Settings > System > For developers) or to administrators; turn Developer Mode on, or tell "
                   "the recipe's authors, whose build can copy the file instead";
        }
    }
#ifndef _WIN32
    // a program of the machine the build looked for, hidden from it (docs/PLAN.md decision 176)
    if (auto const hidden = detail::hidden_programs_in_log(text, detail::system_directories()); !hidden.empty()) {
        std::string names;
        for (std::string const& name : hidden) names += (names.empty() ? "'" : ", '") + name + "'";
        return "hint: the build looked for " + names + ", which this machine has but builds do not see: of its system directories "
               "they see the base programs and the compiler's alone, the same on every machine (recipe-toml.md 13); a recipe declares "
               "a program it runs in [toolchains], with the tool recipe that builds it ('default-recipe')";
    }
#else
    // a program of Visual Studio's environment left out of the slice's PATH (docs/PLAN.md decision 183)
    if (auto const hidden = detail::hidden_programs_in_log(text, hidden_directories); !hidden.empty()) {
        std::string names;
        for (std::string const& name : hidden) names += (names.empty() ? "'" : ", '") + name + "'";
        return "hint: the build looked for " + names + ", which Visual Studio has but builds do not see: they see its compiler and "
               "the tools of the toolchain, and CMake and Ninja of their recipes alone (recipe-toml.md 13); a recipe declares a program "
               "it runs in [toolchains], with the tool recipe that builds it ('default-recipe')";
    }
#endif
    return {};
}

// What the 32-bit programs of a build miss, for a warning or a failed build's hint; empty: there were none.
std::string text_of_32_bit(std::vector<std::string> const& programs)
{
    if (programs.empty()) return {};
    std::string names;
    for (std::string const& p : programs) names += (names.empty() ? "" : ", ") + p;
    return "32-bit programs ran in this build (" + names + "): otok-sandbox.dll is 64-bit and does not reach them, so what "
           "they start does not see the drive letters of the build's paths, and in the sandbox they lack the help it gives "
           "its programs; a build that can take the 64-bit tools of its toolchain should take them";
}

// The 32-bit programs a failed build's hint names: those but the Visual Studio Installer's vswhere.exe, which b2's msvc.jam and
// meson run in many builds, finds Visual Studio and starts nothing (docs/PLAN.md decisions 173, 180).
std::vector<std::string> suspect_32_bit(std::vector<std::string> programs)
{
    std::erase_if(programs, [](std::string const& p) {
        constexpr std::string_view vswhere = "vswhere.exe";
        return std::ranges::equal(p, vswhere, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
    });
    return programs;
}

std::string timestamp()
{
    std::time_t const now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y%m%d-%H%M%S", &tm);
    return text;
}

// The files of a working tree that a commit of it could hold, as a dev slice takes them (otok-dev-toml.md 4): those git
// does not ignore, tracked or not, and so in its submodules; nothing for a directory that is no checkout, or without git.
result<std::optional<std::vector<std::string>>> files_of_checkout(std::optional<git_tool> const& git, fs::path const& tree, fs::path const& log)
{
    std::error_code ec;
    if (!git || !fs::exists(tree / ".git", ec)) return std::nullopt;
    auto listed = run_git(*git, {"ls-files", "-z", "--cached", "--others", "--exclude-standard"}, tree, log, true);
    if (!listed) return std::unexpected{listed.error()};
    std::vector<std::string> files;
    for (std::size_t at = 0; at < listed->size();) {
        std::size_t const end = std::min(listed->find('\0', at), listed->size());
        std::string const name = listed->substr(at, end - at);
        at = end + 1;
        if (name.empty()) continue;
        fs::path const path = tree / path_from_utf8(name);
        if (fs::is_directory(path, ec) && fs::exists(path / ".git", ec)) {
            auto inner = files_of_checkout(git, path, log);
            if (!inner) return std::unexpected{inner.error()};
            if (*inner) {
                for (std::string const& f : **inner) files.push_back(name + "/" + f);
            }
            continue;
        }
        files.push_back(name);
    }
    return files;
}

// A working tree of otok.dev.toml copied to `to` (made anew): what git does not ignore in a checkout, else all of it; files
// with their times, so that a kept build directory sees unchanged files as unchanged (otok-dev-toml.md 4).
result<void> copy_working_tree(std::optional<git_tool> const& git, fs::path const& from, fs::path const& to, fs::path const& log)
{
    std::error_code ec;
    fs::remove_all(long_path(to), ec);
    auto files = files_of_checkout(git, from, log);
    if (!files) return std::unexpected{files.error()};
    if (!*files) return copy_tree(from, to);
    for (std::string const& name : **files) {
        fs::path const source = from / path_from_utf8(name);
        fs::path const target = to / path_from_utf8(name);
        if (!fs::is_regular_file(long_path(source), ec)) continue;  // deleted but still listed, or a directory
        fs::create_directories(long_path(target.parent_path()), ec);
        fs::copy_file(long_path(source), long_path(target), fs::copy_options::overwrite_existing, ec);
        if (ec) return fail("cannot copy '" + slashed(source) + "': " + ec.message());
        fs::last_write_time(long_path(target), fs::last_write_time(long_path(source), ec), ec);
    }
    fs::create_directories(long_path(to), ec);
    return {};
}

// Writes a file unless it has the text already: a kept work directory's build tool sees it unchanged (otok-dev-toml.md 4).
void write_if_changed(fs::path const& file, std::string const& text)
{
    if (read_file(file).value_or(std::string{}) == text && fs::exists(file)) return;
    std::ofstream{file, std::ios::binary} << text;
}

// The pkg-config files of a slice made to find it where it is, not where it was built (build-lua-api.md 8, docs/PLAN.md
// decision 72): the `prefix` variable that names the build's prefix becomes `${pcfiledir}/../..`, and the prefix
// elsewhere `${prefix}` (or `${pcfiledir}/../..` in a file without that variable).
// Why a slice cannot take the modules of its [system] (recipe-toml.md 3.3): those the machine lacks and the packages of its
// distribution that give them, or why its pkg-config could not be asked.
std::string system_lack_message(system_lack const& lack, recipe const& rec, std::string const& os_release)
{
    if (!lack.failure.empty()) {
        return lack.failure + "; the modules of [system] are asked of the machine's pkg-config (recipe-toml.md 3.3): install pkg-config "
            "(or pkgconf) and the packages that give them";
    }
    std::string names;
    for (std::string const& m : lack.missing) names += (names.empty() ? "" : ", ") + m;
    std::string message = "the build machine lacks the pkg-config modules " + names + " of [system] (recipe-toml.md 3.3)";
    std::vector<std::string> const distributions = os_release_distributions(os_release);
    for (std::string const& d : distributions) {
        auto const it = rec.system_packages.find(d);
        if (it == rec.system_packages.end()) continue;
        std::string packages;
        for (std::string const& package : it->second) packages += (packages.empty() ? "" : " ") + package;
        return message + "; on " + distributions.front() + (d == distributions.front() ? "" : " (" + d + ")") + ": " + packages;
    }
    if (!rec.system_packages.empty()) {
        std::string known;
        for (auto const& [d, packages] : rec.system_packages) known += (known.empty() ? "" : ", ") + d;
        message += "; the recipe names their packages for " + known;
    }
    return message;
}

void relocate_pkg_config(fs::path const& prefix)
{
    std::vector<std::string> forms{path_to_utf8(prefix), slashed(prefix)};
    if (forms[0] == forms[1]) forms.pop_back();
    // the prefix itself, not a longer name beside it
    auto const find_form = [&](std::string const& text, std::size_t from) -> std::pair<std::size_t, std::size_t> {
        std::pair<std::size_t, std::size_t> found{std::string::npos, 0};
        for (std::string const& form : forms) {
            for (std::size_t at = text.find(form, from); at != std::string::npos && at < found.first; at = text.find(form, at + 1)) {
                std::size_t const end = at + form.size();
                if (end == text.size() || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '-' || text[end] == '_' || text[end] == '.')) {
                    found = {at, form.size()};
                    break;
                }
            }
        }
        return found;
    };
    std::error_code ec;
    for (char const* dir : {"lib/pkgconfig", "share/pkgconfig"}) {
        for (auto const& entry : fs::directory_iterator{prefix / dir, ec}) {
            if (entry.path().extension() != ".pc" || !entry.is_regular_file(ec) || entry.is_symlink(ec)) continue;
            auto const text = read_file(entry.path());
            if (!text) continue;
            std::string const here = "${pcfiledir}/" + relative_to(prefix, entry.path().parent_path());
            std::vector<std::string> lines;
            for (std::size_t at = 0; at < text->size();) {
                std::size_t const end = std::min(text->find('\n', at), text->size());
                lines.push_back(text->substr(at, end - at));
                at = end + 1;
            }
            auto const is_prefix_line = [&](std::string const& line) {
                if (!line.starts_with("prefix=")) return false;
                std::string value = line.substr(7);
                while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '/')) value.pop_back();
                return std::ranges::find(forms, value) != forms.end();
            };
            bool const has_prefix = std::ranges::any_of(lines, is_prefix_line);
            std::string out;
            for (std::size_t i = 0; i < lines.size(); ++i) {
                std::string line = lines[i];
                if (is_prefix_line(line)) {
                    line = "prefix=" + here + (line.ends_with("\r") ? "\r" : "");
                } else {
                    std::string const by = has_prefix ? "${prefix}" : here;
                    for (std::size_t from = 0;;) {
                        auto const [at, size] = find_form(line, from);
                        if (at == std::string::npos) break;
                        line.replace(at, size, by);
                        from = at + by.size();
                    }
                }
                out += line;
                if (i + 1 < lines.size() || text->ends_with("\n")) out += '\n';
            }
            if (out != *text) std::ofstream{entry.path(), std::ios::binary} << out;
        }
    }
}

// Whether `file` is what a failure keeps beside its work directory: logs and the key (cache.md 7.1).
bool kept_beside(std::string const& file)
{
    return file == "key.txt" || file == "sandbox.log" || file.ends_with(".log");
}

// Leaves only the logs and keys in the earlier failures of `name` kept in `failed`: one work directory per slice, that
// of its last failure (docs/PLAN.md decision 185). Directories `<name>-<YYYYmmdd-HHMMSS>[-<n>]` alone, so that the
// `-debug` slice of the same name is not one of them.
void drop_earlier_work(fs::path const& failed, std::string const& name)
{
    std::error_code ec;
    static std::regex const stamp{R"(\d{8}-\d{6}(-\d+)?)"};
    for (auto it = fs::directory_iterator{long_path(failed), ec}; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::string const dir = path_to_utf8(it->path().filename());
        std::error_code dec;
        if (!dir.starts_with(name + "-") || !std::regex_match(dir.substr(name.size() + 1), stamp) || !it->is_directory(dec)) continue;
        for (auto in = fs::directory_iterator{it->path(), dec}; !dec && in != fs::directory_iterator{}; in.increment(dec)) {
            std::error_code rec;
            if (in->is_regular_file(rec) && kept_beside(path_to_utf8(in->path().filename()))) continue;
            fs::remove_all(in->path(), rec);
        }
    }
}

// Keeps what a failed build leaves for inspection in `failed/<name>-<time>/` (cache.md 7.1): the whole work directory
// with the key it was built for, the earlier failures of the slice keeping their logs only unless `keep_all`
// (keep-build-dirs); the log alone when `whole` is false (a dev slice, whose work directory stays where it is). What to
// add to the message; the kept log in `kept_log`.
std::string keep_failure(cache_store const& cache, fs::path const& work, fs::path const& log, std::string const& key, std::string const& name,
    bool whole, bool keep_all, bool remove_work = true, fs::path* kept_log = nullptr)
{
    std::error_code ec;
    // a second failure within the second: "-2"
    fs::path kept = cache.root() / "failed" / (name + "-" + timestamp());
    for (int n = 2; fs::exists(long_path(kept), ec); ++n) kept.replace_filename(name + "-" + timestamp() + "-" + std::to_string(n));
    fs::create_directories(long_path(kept.parent_path()), ec);
    if (whole) {
        if (!keep_all) drop_earlier_work(kept.parent_path(), name);
        rename_path(work, kept, ec);
        if (!ec) {
            std::ofstream{long_path(kept / "key.txt"), std::ios::binary} << key;
            if (kept_log) *kept_log = kept / log.filename();
            return "\nthe work directory is kept in '" + slashed(kept) + "'";
        }
    }
    fs::create_directories(long_path(kept), ec);
    fs::copy_file(long_path(log), long_path(kept / log.filename()), fs::copy_options::overwrite_existing, ec);
    bool const copied = !ec;
    // otok-sandbox.dll's lines beside it: refusals, 32-bit programs, exceptions (docs/PLAN.md decision 180)
    if (fs::path const sandbox_log = log.parent_path() / "sandbox.log"; copied && fs::exists(long_path(sandbox_log), ec))
        fs::copy_file(long_path(sandbox_log), long_path(kept / "sandbox.log"), fs::copy_options::overwrite_existing, ec);
    if (remove_work) fs::remove_all(long_path(work), ec);
    if (!copied) return "";
    std::ofstream{long_path(kept / "key.txt"), std::ios::binary} << key;
    if (kept_log) *kept_log = kept / log.filename();
    return "\nthe whole log is in '" + slashed(kept / log.filename()) + "'";
}

// Gives the lines appended to a log while it is written to `line` (`-vv`, docs/PLAN.md decision 59); the
// last ones when destroyed.
class log_follower
{
public:
    log_follower(fs::path log, std::function<void(std::string const&)> line) : log_{std::move(log)}, line_{std::move(line)}
    {
        thread_ = std::thread{[this] {
            std::unique_lock lock{m_};
            while (!stop_changed_.wait_for(lock, std::chrono::milliseconds{100}, [this] { return stop_; })) read();
        }};
    }

    ~log_follower()
    {
        {
            std::lock_guard lock{m_};
            stop_ = true;
        }
        stop_changed_.notify_all();
        thread_.join();
        read();
        if (!partial_.empty()) line_(partial_);
    }

    log_follower(log_follower const&) = delete;
    log_follower& operator=(log_follower const&) = delete;

private:
    // opened for each read, so that the file is never held open meanwhile (Windows could not move it)
    void read()
    {
        std::ifstream in{log_, std::ios::binary};
        if (!in) return;
        in.seekg(static_cast<std::streamoff>(read_));
        std::string chunk{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        read_ += chunk.size();
        for (char c : chunk) {
            if (c != '\n') {
                partial_ += c;
                continue;
            }
            if (!partial_.empty() && partial_.back() == '\r') partial_.pop_back();
            line_(partial_);
            partial_.clear();
        }
    }

    fs::path log_;
    std::function<void(std::string const&)> line_;
    std::uintmax_t read_ = 0;
    std::string partial_;
    std::mutex m_;
    std::condition_variable stop_changed_;
    bool stop_ = false;
    std::thread thread_;
};

// The values of a key.txt (cache-key.md 3): `name = value` lines.
std::map<std::string, std::string> read_key(fs::path const& file)
{
    std::map<std::string, std::string> values;
    std::istringstream in{read_file(file).value_or("")};
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (std::size_t const eq = line.find(" = "); eq != std::string::npos) values.emplace(line.substr(0, eq), line.substr(eq + 3));
    }
    return values;
}

// ---- result.toml: what build returned, relative to the entry's prefix

}  // namespace

std::set<std::string> detail::exported_libraries(resolved_package const& p, std::size_t c, std::string const& os, std::string const& platform)
{
    std::set<std::string> out;
    merged_options const& options = p.configurations[c].options;
    for (recipe_dependency const& d : p.chosen.recipe->dependencies) {
        if (d.export_symbols && (!d.when || condition_holds(*d.when, options, os, platform))) out.insert(d.library);
    }
    return out;
}

std::vector<fs::path> detail::hidden_archives(resolution const& r, resolved_package const& p, std::size_t c, std::string const& os,
    std::string const& platform, std::function<built_slice const*(resolved_package const&)> const& dep_slice)
{
    // what p's own recipe exports, on every path: `export` means something only where the recipe's library is dynamic
    // (recipe-toml.md 9), so that of a static dependency's recipe on the way is not asked (docs/PLAN.md decision 178)
    std::set<std::string> const exported = exported_libraries(p, c, os, platform);
    std::vector<fs::path> out;
    std::set<std::string> seen;
    auto const visit = [&](auto& self, resolved_package const& of) -> void {
        merged_options const& options = of.configurations[c].options;
        for (recipe_dependency const& d : of.chosen.recipe->dependencies) {
            if (d.when && !condition_holds(*d.when, options, os, platform)) continue;
            resolved_package const* dp = r.find(d.library, p.target);
            if (!dp || !seen.insert(d.library).second) continue;
            built_slice const* s = dep_slice(*dp);
            if (!s || s->spec.linkage != "static") continue;
            if (!exported.contains(d.library)) {
                for (auto const& [name, lib] : s->output.libraries) {
                    if (binary_kind_of(lib) == binary_kind::archive) out.push_back(lib);
                }
            }
            // an exported library's own static dependencies are hidden unless p's recipe exports them too
            self(self, *dp);
        }
    };
    visit(visit, p);
    return out;
}

std::vector<std::string> detail::programs_32_bit(fs::path const& sandbox_log)
{
    std::vector<std::string> out;
    std::string const text = read_file(sandbox_log).value_or("");
    constexpr std::string_view marker = " started-32-bit ";
    for (std::size_t at = text.find(marker); at != std::string::npos; at = text.find(marker, at + 1)) {
        std::size_t const start = at + marker.size();
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string_view line = std::string_view{text}.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // the status after the path, which may hold spaces
        if (std::size_t const space = line.rfind(' '); space != std::string_view::npos) line = line.substr(0, space);
        std::string_view name = line;
        if (std::size_t const slash = name.find_last_of("\\/"); slash != std::string_view::npos) name.remove_prefix(slash + 1);
        if (!name.empty() && std::ranges::find(out, name) == out.end()) out.emplace_back(name);
    }
    return out;
}

std::vector<detail::sandbox_exception> detail::sandbox_exceptions(fs::path const& sandbox_log)
{
    std::vector<sandbox_exception> out;
    std::string const text = read_file(sandbox_log).value_or("");
    std::size_t from = 0;
    while (from < text.size()) {
        std::size_t end = text.find('\n', from);
        if (end == std::string::npos) end = text.size();
        std::string_view line = std::string_view{text}.substr(from, end - from);
        from = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        sandbox_exception e;
        std::size_t at = line.find(" unhandled-exception ");
        std::size_t marker = std::string_view{" unhandled-exception "}.size();
        e.unhandled = at != std::string_view::npos;
        if (!e.unhandled) {
            at = line.find(" exception ");
            marker = std::string_view{" exception "}.size();
        }
        if (at == std::string_view::npos) continue;
        // "<pid> <program>" before, "<places> <code>" after: the program's name may hold spaces, the places do not
        std::string_view const head = line.substr(0, at);
        std::string_view const tail = line.substr(at + marker);
        std::size_t const space = head.find(' ');
        std::size_t const last = tail.rfind(' ');
        if (space == std::string_view::npos || last == std::string_view::npos) continue;
        e.process = std::string{head.substr(0, space)};
        e.program = std::string{head.substr(space + 1)};
        std::string_view const code = tail.substr(last + 1);
        if (!code.starts_with("0x") || code.size() > 10) continue;
        unsigned value = 0;
        if (std::from_chars(code.data() + 2, code.data() + code.size(), value, 16).ptr != code.data() + code.size()) continue;
        e.code = value;
        for (std::string_view places = tail.substr(0, last); !places.empty();) {
            std::size_t const comma = places.find(',');
            e.places.emplace_back(places.substr(0, comma));
            places = comma == std::string_view::npos ? std::string_view{} : places.substr(comma + 1);
        }
        // the same exception, raised and then not handled: once, as unhandled
        if (e.unhandled)
            std::erase_if(out, [&](sandbox_exception const& o) { return !o.unhandled && o.process == e.process && o.code == e.code && o.places == e.places; });
        out.push_back(std::move(e));
    }
    return out;
}

std::string detail::text_of_sandbox_exceptions(std::vector<sandbox_exception> const& exceptions)
{
    std::string out;
    std::size_t shown = 0;
    for (sandbox_exception const& e : exceptions) {
        if (shown == 5) {
            out += "\n  and " + std::to_string(exceptions.size() - shown) + " more in sandbox.log";
            break;
        }
        process_exit status;
        status.code = static_cast<int>(e.code);
        std::string status_text = describe_exit(status);
        if (std::string_view const prefix = "termination status "; status_text.starts_with(prefix)) status_text.erase(0, prefix.size());
        else if (std::string_view const prefix2 = "exit code "; status_text.starts_with(prefix2)) status_text.erase(0, prefix2.size());
        out += out.empty() ? "" : "\n  ";
        out += e.program + " (process " + e.process + ") " + (e.unhandled ? "was ended by the exception " : "raised the exception ") + status_text;
        if (!e.places.empty()) out += " at " + e.places.front();
        for (std::size_t i = 1; i < e.places.size(); ++i) out += (i == 1 ? ", called from " : ", ") + e.places[i];
        ++shown;
    }
    return out;
}

void detail::restore_launched_programs(fs::path const& root, fs::path const& launchers_dir, std::map<std::string, fs::path> const& programs)
{
    if (programs.empty()) return;
    std::string const dir = path_to_utf8(launchers_dir.generic_u8string()) + "/";
    auto const name_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '+';
    };
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator{long_path(root), ec}; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        std::error_code fec;
        if (it->is_symlink(fec) || !it->is_regular_file(fec)) continue;
        auto const text = read_file(it->path());
        if (!text || text->find(dir) == std::string::npos || text->find('\0') != std::string::npos) continue;
        std::string out;
        std::size_t from = 0;
        for (std::size_t at = text->find(dir); at != std::string::npos; at = text->find(dir, at + 1)) {
            std::size_t end = at + dir.size();
            while (end < text->size() && name_char((*text)[end])) ++end;
            auto const program = programs.find(text->substr(at + dir.size(), end - at - dir.size()));
            if (program == programs.end()) continue;
            out.append(*text, from, at - from);
            out += path_to_utf8(program->second.generic_u8string());
            from = end;
            at = end - 1;
        }
        if (from == 0) continue;
        out.append(*text, from);
        // a new file, not the old one written over: a file linked elsewhere stays as it was; its permissions kept (Qt's scripts)
        auto const perms = fs::status(it->path(), fec).permissions();
        if (write_file_atomic(it->path(), out)) fs::permissions(it->path(), perms, fec);
    }
}

std::string detail::program_launcher(launcher_spec const& l)
{
    std::string const path = path_to_utf8(l.program.generic_u8string());
    std::string text = "#!/bin/sh\n";
    if (!l.unused.empty()) {
        // as a shell says of a program it does not find, so that configure's probes take it for absent
        return text + "# A program the recipe does not use, written by otok (docs/PLAN.md decision 162)\n"
                      "echo " + shell_word("otok: " + l.unused + ": this build does not use it ([toolchains] " + l.unused + " = false in its recipe)")
            + " >&2\nexit 127\n";
    }
    if (l.recorded_as.empty()) {
        text += "# A program of this build's toolchains, written by otok (docs/PLAN.md decision 160): " + path + "\n";
    } else {
        text += "# A program of the machine that the recipe does not declare in [toolchains], written by otok (docs/PLAN.md\n"
                "# decision 160): " + path + ", its call recorded\n"
                "echo " + shell_word(l.recorded_as) + " >> " + shell_word(path_to_utf8(l.record.generic_u8string())) + "\n";
    }
    jobserver_protocol const protocol = l.protocol;
    if (protocol == jobserver_protocol::descriptors || protocol == jobserver_protocol::old_descriptors) {
        // the jobserver as a make before 4.4 takes it from its parent: the fifo as descriptors 3 and 4 (inherit_jobserver)
        std::string const flags = protocol == jobserver_protocol::old_descriptors ? "-j --jobserver-fds=3,4" : "$jobs --jobserver-auth=3,4";
        text += "# a GNU make before 4.4: the jobserver through descriptors 3 and 4, not the fifo MAKEFLAGS names\n"
                "case $MAKEFLAGS in\n"
                "*--jobserver-auth=fifo:*)\n"
                "    fifo=${MAKEFLAGS#*--jobserver-auth=fifo:}\n"
                "    jobs=-j\n"
                "    set -f\n"
                "    for word in ${MAKEFLAGS%%--jobserver-auth=fifo:*}; do\n"
                "        case $word in -j[0-9]*) jobs=$word ;; esac\n"
                "    done\n"
                "    exec 3<>\"$fifo\" 4<>\"$fifo\"\n"
                "    MAKEFLAGS=\"" + flags + "\"\n"
                "    export MAKEFLAGS\n"
                "    ;;\n"
                "esac\n";
    }
    std::string const run = l.interpreter.empty() ? shell_word(path) : shell_word(path_to_utf8(l.interpreter.generic_u8string())) + " " + shell_word(path);
    return text + "exec " + run + " \"$@\"\n";
}

std::span<std::string const> detail::recipe_programs()
{
    // what tool recipes build (otok-dev/recipes): languages and macro processors of configure scripts, parser generators,
    // assemblers, build systems and their parts; never the base system (sh, sed, awk) or the target's compilers and binutils
    static std::vector<std::string> const names{"aclocal", "autoconf", "autoheader", "autom4te", "automake", "autoreconf", "bison",
        "cmake", "cpack", "ctest", "flex", "gm4", "gmake", "gperf", "lex", "libtool", "libtoolize", "m4", "make", "meson", "nasm",
        "ninja", "perl", "pkg-config", "pkgconf", "python", "python3", "yacc", "yasm"};
    return names;
}

std::span<std::string const> detail::program_aliases(std::string_view toolchain)
{
    static std::map<std::string, std::vector<std::string>, std::less<>> const aliases{
        {"m4", {"gm4"}},
        {"make", {"gmake"}},
        {"pkg-config", {"pkgconf"}},
        {"python", {"python3"}},
    };
    auto const it = aliases.find(toolchain);
    if (it == aliases.end()) return {};
    return it->second;
}

std::span<std::string const> detail::companion_programs(std::string_view toolchain)
{
    static std::map<std::string, std::vector<std::string>, std::less<>> const companions{
        {"bison", {"yacc"}},
        {"cmake", {"cpack", "ctest"}},
        {"flex", {"lex"}},
        {"m4", {"gm4"}},
        {"make", {"gmake"}},
        {"pkg-config", {"pkgconf"}},
        {"python", {"python3"}},
    };
    auto const it = companions.find(toolchain);
    if (it == companions.end()) return {};
    return it->second;
}

std::span<std::string const> detail::base_programs()
{
    // what a POSIX build takes from the system: the shell and the utilities of POSIX and coreutils, the archivers, a few of
    // the C library's and of macOS's; never what tool recipes build (perl, python, m4, make, bison…: decision 160's list) or
    // a compiler (the target's, toolchain_profile::system_programs)
    static std::vector<std::string> const names{"[", "arch", "ash", "awk", "base64", "basename", "bash", "bunzip2", "bzcat", "bzip2",
        "cat", "chgrp", "chmod", "chown", "cksum", "cmp", "codesign", "comm", "cp", "cpio", "csplit", "cut", "dash", "date", "dd", "df",
        "diff", "diff3", "dirname", "ditto", "du", "echo", "egrep", "env", "expand", "expr", "false", "fgrep", "find", "fmt", "fold",
        "gawk", "getconf", "getopt", "grep", "gunzip", "gzip", "head", "hostname", "iconv", "id", "install", "join", "kill", "ldconfig",
        "ldd", "ln", "locale", "logname", "ls", "lzcat", "lzma", "mawk", "md5", "md5sum", "mkdir", "mkfifo", "mktemp", "mv", "nawk",
        "nice", "nl", "nohup", "nproc", "od", "paste", "patch", "plutil", "printenv", "printf", "pwd", "readlink", "realpath", "rm",
        "rmdir", "sdiff", "sed", "seq", "sh", "sha1sum", "sha224sum", "sha256sum", "sha384sum", "sha512sum", "shasum", "sleep", "sort",
        "split", "stat", "sum", "sw_vers", "sync", "sysctl", "tac", "tail", "tar", "tee", "test", "time", "timeout", "touch", "tr", "true",
        "truncate", "tsort", "tty", "uname", "unexpand", "uniq", "unlink", "unlzma", "unxz", "wc", "which", "whoami", "xargs", "xcode-select",
        "xcrun", "xz", "xzcat", "yes", "zcat"};
    return names;
}

std::span<std::string const> detail::system_directories()
{
    static std::vector<std::string> const dirs{"/usr/bin", "/bin", "/usr/sbin", "/sbin", "/usr/local/bin", "/usr/local/sbin"};
    return dirs;
}

bool detail::program_named(std::string_view name, std::span<std::string const> names)
{
    return std::ranges::any_of(names, [name](std::string const& n) {
        return n.ends_with('*') ? name.starts_with(std::string_view{n}.substr(0, n.size() - 1)) : name == n;
    });
}

namespace {

// A directory of PATH as a system directory names it: without the slashes at its end.
std::string_view without_trailing_slashes(std::string_view dir)
{
    while (dir.size() > 1 && dir.back() == '/') dir.remove_suffix(1);
    return dir;
}

bool is_executable_file(fs::path const& p)
{
    std::error_code ec;
    auto const st = fs::status(p, ec);
    return !ec && fs::is_regular_file(st)
        && (st.permissions() & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) != fs::perms::none;
}

}  // namespace

detail::visible_programs detail::hide_system_directories(std::string_view path, std::span<std::string const> system_dirs,
    std::span<std::string const> allowed)
{
    visible_programs out;
    std::set<std::string, std::less<>> found;  // the names of `allowed` a directory before has
    std::string_view rest = path;
    while (true) {
        std::size_t const end = std::min(rest.find(':'), rest.size());
        std::string_view const dir = without_trailing_slashes(rest.substr(0, end));
        if (!dir.empty()) {
            bool const system = std::ranges::find(system_dirs, dir) != system_dirs.end();
            if (!system) out.path += (out.path.empty() ? "" : ":") + std::string{dir};
            std::error_code ec;
            for (auto it = fs::directory_iterator{path_from_utf8(dir), ec}; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
                std::string const name = path_to_utf8(it->path().filename());
                if (found.contains(name) || !program_named(name, allowed) || !is_executable_file(it->path())) continue;
                found.insert(name);
                if (system) out.links.emplace(name, it->path());
            }
        }
        if (end == rest.size()) break;
        rest.remove_prefix(end + 1);
    }
    return out;
}

std::vector<std::string> detail::hidden_programs_in_log(std::string_view log, std::span<std::string const> system_dirs)
{
    std::vector<std::string> out;
    auto const take = [&](std::string_view name) {
        // the quotes of env and of Python's messages, ASCII or typographic
        auto const strip = [&name](std::string_view q) {
            if (name.starts_with(q)) name.remove_prefix(q.size());
            if (name.ends_with(q)) name.remove_suffix(q.size());
        };
        while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.remove_prefix(1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\r')) name.remove_suffix(1);
        strip("'");
        strip("\"");
        if (name.starts_with("\xE2\x80\x98")) name.remove_prefix(3);  // ‘
        if (name.ends_with("\xE2\x80\x99")) name.remove_suffix(3);    // ’
        if (name.empty() || name.find_first_of("/ \t") != std::string_view::npos) return;
        if (std::ranges::find(out, name) != out.end()) return;
        // Windows: a program named without its extension
        bool const bare = name.find('.') == std::string_view::npos;
        for (std::string const& dir : system_dirs) {
            if (is_executable_file(path_from_utf8(dir) / path_from_utf8(name))
                || (bare && is_executable_file(path_from_utf8(dir) / path_from_utf8(std::string{name} + ".exe")))) {
                out.emplace_back(name);
                return;
            }
        }
    };
    std::size_t start = 0;
    while (start < log.size()) {
        std::size_t const stop = std::min(log.find('\n', start), log.size());
        std::string_view line = log.substr(start, stop - start);
        start = stop + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // cmd: "'cmake' is not recognized as an internal or external command,"
        if (std::size_t const at = line.find(" is not recognized as an internal or external command"); at != std::string_view::npos) {
            take(line.substr(0, at));
            continue;
        }
        // meson: "Program 'cmake' not found or not executable"
        if (std::size_t const at = line.find("Program '"); at != std::string_view::npos) {
            std::string_view rest = line.substr(at + 8);
            if (std::size_t const end = rest.find("' not found"); end != std::string_view::npos) {
                take(rest.substr(0, end));
                continue;
            }
        }
        // CMake: "CMake was unable to find a build program corresponding to \"Ninja\""
        if (std::size_t const at = line.find("unable to find a build program corresponding to \""); at != std::string_view::npos) {
            std::string_view const rest = line.substr(at + 49);
            take(rest.substr(0, rest.find('"')));
            continue;
        }
        // Python: "No such file or directory: 'bison'"
        if (std::size_t const at = line.find("No such file or directory: "); at != std::string_view::npos) {
            take(line.substr(at + 27));
            continue;
        }
        // "sh: 1: bison: not found", "bash: bison: command not found", "env: 'python3': No such file or directory",
        // "make: bison: No such file or directory": the part before the marker, after the last ": "
        for (std::string_view const marker : {std::string_view{": command not found"}, std::string_view{": not found"},
                 std::string_view{": No such file or directory"}}) {
            if (!line.ends_with(marker)) continue;
            std::string_view before = line.substr(0, line.size() - marker.size());
            if (std::size_t const colon = before.rfind(": "); colon != std::string_view::npos) before.remove_prefix(colon + 2);
            take(before);
            break;
        }
    }
    return out;
}

result<std::string> detail::write_result(build_output const& out, fs::path const& slice_prefix, bool virtual_paths)
{
    // as build_script checks the paths build.lua returns, which are in this form: resolved, through the drive on Windows
    std::error_code ec;
    fs::path const prefix = virtual_drives::resolved(slice_prefix, virtual_paths, ec);
    std::optional<std::string> wrong;
    auto const relative = [&](std::string const& what, fs::path const& p) {
        fs::path const r = p.lexically_relative(prefix);
        if (!wrong && (r.empty() || r.has_root_name() || r.has_root_directory() || *r.begin() == "..")) {
            wrong = "cannot record " + what + " ('" + slashed(p) + "') relative to the slice's prefix ('" + slashed(prefix) + "')";
        }
        return toml_string(slashed(r));
    };
    std::string text = "# What build.lua returned, relative to prefix/.\n";
    if (out.headers) text += "headers = " + relative("headers", *out.headers) + "\n";
    if (out.module_map) text += "module-map = " + relative("module-map", *out.module_map) + "\n";
    if (out.tree) text += "tree = " + relative("tree", *out.tree) + "\n";
    auto const table = [&](char const* name, std::map<std::string, fs::path> const& paths) {
        if (paths.empty() && std::string_view{name} != "libraries") return;
        text += std::string{"\n["} + name + "]\n";
        for (auto const& [key, p] : paths) text += toml_string(key) + " = " + relative(std::string{name} + "." + key, p) + "\n";
    };
    table("libraries", out.libraries);
    table("runtimes", out.runtimes);
    table("symbols", out.symbols);
    table("library-headers", out.library_headers);
    table("library-module-maps", out.library_module_maps);
    table("data", out.data);
    table("programs", out.programs);
    if (!out.interpreters.empty()) {
        text += "\n[program-interpreters]\n";
        for (auto const& [program, toolchain] : out.interpreters) text += toml_string(program) + " = " + toml_string(toolchain) + "\n";
    }
    // the machine's, as they were found
    if (!out.undeclared.empty()) {
        text += "\n[undeclared-programs]\n";
        for (auto const& [program, found] : out.undeclared) text += toml_string(program) + " = " + toml_string(slashed(found)) + "\n";
    }
    if (wrong) return fail(*wrong);
    return text;
}

namespace {

// What an entry's build returned, every path checked (cache.md 6.2): a damaged entry is an error saying why.
result<build_output> read_result(fs::path const& entry)
{
    fs::path const file = entry / "result.toml";
    fs::path const prefix = entry / "prefix";
    std::string const damaged = "the cache entry '" + slashed(entry) + "' is damaged: ";
    auto content = read_file(file);
    if (!content) return fail(damaged + content.error().message);
    toml::table t;
    try {
        t = toml::parse(*content);
    } catch (toml::parse_error const& e) {
        return fail(damaged + std::string{e.description()});
    }
    build_output out;
    std::optional<std::string> wrong;
    // a file, or (headers, data) anything that is there
    auto const path = [&](std::string const& what, std::string const& relative, bool file) {
        fs::path const r = path_from_utf8(relative);
        fs::path const full = prefix / r;
        if (wrong) return full;
        std::error_code ec;
        if (relative.empty()) {
            wrong = what + " is empty";
        } else if (r.has_root_name() || r.has_root_directory()) {
            wrong = what + " '" + relative + "' is not relative to prefix/";
        } else if (std::ranges::find(r, fs::path{".."}) != r.end()) {
            wrong = what + " '" + relative + "' leaves prefix/";
        } else if (file ? !fs::is_regular_file(long_path(full), ec) : !fs::exists(long_path(full), ec)) {
            wrong = what + " '" + relative + "' is not " + (file ? "a file" : "there");
        }
        return full;
    };
    if (auto h = t["headers"].value<std::string>()) out.headers = path("headers", *h, false);
    if (auto m = t["module-map"].value<std::string>()) out.module_map = path("module-map", *m, true);
    if (auto tr = t["tree"].value<std::string>()) {
        out.tree = path("tree", *tr, false);
        if (*tr == ".") out.tree = prefix;  // the prefix itself, normally
    }
    auto const table = [&](char const* name, std::map<std::string, fs::path>& paths, bool files) {
        if (toml::table const* tt = t[name].as_table()) {
            for (auto const& [key, value] : *tt) {
                std::string const what = std::string{name} + "." + std::string{key.str()};
                if (auto s = value.value<std::string>()) paths.emplace(std::string{key.str()}, path(what, *s, files));
                else if (!wrong) wrong = what + " is not a string";
            }
        }
    };
    table("libraries", out.libraries, true);
    table("runtimes", out.runtimes, true);
    table("symbols", out.symbols, true);
    table("library-headers", out.library_headers, false);
    table("library-module-maps", out.library_module_maps, true);
    table("data", out.data, false);
    table("programs", out.programs, true);
    if (toml::table const* tt = t["program-interpreters"].as_table()) {
        for (auto const& [key, value] : *tt) {
            if (auto s = value.value<std::string>()) out.interpreters.emplace(std::string{key.str()}, *s);
        }
    }
    if (toml::table const* tt = t["undeclared-programs"].as_table()) {
        for (auto const& [key, value] : *tt) {
            if (auto s = value.value<std::string>()) out.undeclared.emplace(std::string{key.str()}, path_from_utf8(*s));
        }
    }
    if (wrong) return fail(damaged + *wrong);
    return out;
}

// What a dependency gives build.lua (build-lua-api.md 4).
slice_dependency dependency_of(built_slice const& s, resolved_package const& p, std::size_t configuration)
{
    slice_dependency d;
    d.prefix = s.entry / "prefix";
    d.include = s.output.headers ? *s.output.headers : d.prefix / "include";
    d.libraries = s.output.libraries;
    std::set<fs::path> dirs;
    for (auto const& [name, lib] : s.output.libraries) dirs.insert(lib.parent_path());
    d.lib_dirs.assign(dirs.begin(), dirs.end());
    d.bin = d.prefix / "bin";
    d.version = p.chosen.recipe->version->str();
    d.linkage = s.spec.linkage;
    d.defines = s.defines;
    for (auto const& [name, value] : p.configurations[configuration].options) {
        // a file option: whether the project gave one (build-lua-api.md 4); the file was the dependency's
        option_schema const* o = p.chosen.recipe->find_option(name);
        if (o && o->type == option_type::file) d.options.emplace(name, option_data{!std::get<std::string>(value).empty()});
        else d.options.emplace(name, value);
    }
    return d;
}

// Flags as a TOML array, for the slice key (cache-key.md 3).
std::string flags_text(std::vector<std::string> const& flags)
{
    std::string text = "[";
    for (std::string const& f : flags) text += (text.size() > 1 ? ", " : "") + toml_string(f);
    return text + "]";
}

// Flags as one string in a CMake file: quotes, backslashes and `$` escaped.
std::string cmake_flags_string(std::vector<std::string> const& flags)
{
    std::string text;
    for (std::string const& f : flags) {
        if (!text.empty()) text += ' ';
        for (char c : f) {
            if (c == '"' || c == '\\' || c == '$') text += '\\';
            text += c;
        }
    }
    return text;
}

// The flags without the standard's (otok-toml.md 5.1), which CMake gives in its builds.
std::vector<std::string> without_standard(std::vector<std::string> const& flags)
{
    std::vector<std::string> kept;
    for (std::string const& f : flags)
        if (!f.starts_with("-std=") && !f.starts_with("/std:") && !f.starts_with("-std:")) kept.push_back(f);
    return kept;
}

// The flags part of the CMake toolchain file (build-lua-api.md 6.2): every flag of the slice in the
// *_INIT variables, and no configuration flags of CMake's own after them. The standards are CMake's
// variables, not flags: CMake adds the flag it knows for the compiler after the *_INIT ones, so otok's would come
// twice, and differ from CMake's where it knows a newer one (MSVC's /std:c++23 beside /std:c++latest, D9025).
std::string cmake_flags(slice_toolchain const& t, std::optional<int> c_standard, std::optional<int> cxx_standard)
{
    std::string const ld = cmake_flags_string(t.ldflags);
    std::string const c = cmake_flags_string(without_standard(t.cflags));
    std::string const cxx = cmake_flags_string(without_standard(t.cxxflags));
    std::string text;
    // try_compile of projects whose minimum is below 3.8 takes the standards too, as it took otok's flags; otok.cmake
    // passes it on the command line as well, read by cmake_minimum_required before this file
    if (c_standard || cxx_standard) text += "\n# The standards (otok-toml.md 5.1): CMake gives their flags; Objective-C takes C's.\n"
                                            "set(CMAKE_POLICY_DEFAULT_CMP0067 NEW CACHE STRING \"try_compile takes the standards of otok\")\n";
    for (auto const& [lang, standard] : {std::pair{"C", c_standard}, std::pair{"CXX", cxx_standard}}) {
        if (!standard) continue;
        // C89 is CMake's 90
        std::string const value = std::to_string(*standard == 89 && std::string_view{lang} == "C" ? 90 : *standard);
        text += std::string{"set(CMAKE_"} + lang + "_STANDARD " + value + " CACHE STRING \"The standard of otok\")\n"
                "set(CMAKE_" + lang + "_STANDARD_REQUIRED ON CACHE BOOL \"The standard of otok\")\n"
                "set(CMAKE_" + lang + "_EXTENSIONS ON CACHE BOOL \"The standard of otok\")\n";
    }
    text += "\n# Flags: otok's, then the project's (otok-toml.md 4.3); CMake adds no configuration flags of its own.\n"
           "set(CMAKE_C_FLAGS_INIT \"" + c + "\")\n"
           "set(CMAKE_CXX_FLAGS_INIT \"" + cxx + "\")\n"
           "set(CMAKE_OBJC_FLAGS_INIT \"" + c + "\")\n"
           "set(CMAKE_OBJCXX_FLAGS_INIT \"" + cxx + "\")\n"
           "set(CMAKE_ASM_FLAGS_INIT \"" + c + "\")\n"
           "set(CMAKE_EXE_LINKER_FLAGS_INIT \"" + ld + "\")\n"
           "set(CMAKE_SHARED_LINKER_FLAGS_INIT \"" + ld + "\")\n"
           "set(CMAKE_MODULE_LINKER_FLAGS_INIT \"" + ld + "\")\n";
    if (!t.arflags.empty()) text += "set(CMAKE_STATIC_LINKER_FLAGS_INIT \"" + cmake_flags_string(t.arflags) + "\")\n";
    if (t.configurations.empty()) {
        return text + "foreach(otok_lang C CXX OBJC OBJCXX)\n"
                      "    foreach(otok_config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)\n"
                      "        set(CMAKE_${otok_lang}_FLAGS_${otok_config} \"\" CACHE STRING \"Empty: otok gives every flag\")\n"
                      "    endforeach()\n"
                      "endforeach()\n";
    }
    // a slice of both configurations (build-lua-api.md 3.6): what each adds, Debug's for Debug and Release's for the others
    auto const of = [&](std::string const& configuration) {
        auto const it = t.configurations.find(configuration);
        return it == t.configurations.end() ? slice_toolchain::configuration_flags{} : it->second;
    };
    text += "# Each configuration's own flags, as otok gives them (build-lua-api.md 3.6).\n";
    for (char const* config : {"DEBUG", "RELEASE", "RELWITHDEBINFO", "MINSIZEREL"}) {
        auto const flags = of(std::string_view{config} == "DEBUG" ? "debug" : "release");
        std::string const cf = cmake_flags_string(flags.cflags), cxxf = cmake_flags_string(flags.cxxflags), ldf = cmake_flags_string(flags.ldflags);
        for (auto const& [lang, value] : {std::pair{"C", cf}, std::pair{"CXX", cxxf}, std::pair{"OBJC", cf}, std::pair{"OBJCXX", cxxf}, std::pair{"ASM", cf}}) {
            text += std::string{"set(CMAKE_"} + lang + "_FLAGS_" + config + " \"" + value + "\" CACHE STRING \"The configuration's flags of otok\")\n";
        }
        for (char const* kind : {"EXE", "SHARED", "MODULE"}) {
            text += std::string{"set(CMAKE_"} + kind + "_LINKER_FLAGS_" + config + " \"" + ldf + "\" CACHE STRING \"The configuration's flags of otok\")\n";
        }
    }
    return text;
}

std::string source_pin(locked_location const& l)
{
    switch (l.type) {
    case locked_location::kind::archive: return "archive:" + l.sha256;
    case locked_location::kind::git: return "git:" + l.commit + (l.submodules ? "+submodules" : "");
    case locked_location::kind::path: return "path:" + l.sha256;
    case locked_location::kind::local: return "local";
    }
    return "?";
}

}

std::string package_key(std::string const& library, bool tool)
{
    return (tool ? "tool:" : "") + library;
}

std::vector<std::pair<std::string, std::string>> undeclared_program_problems(std::span<built_package const> built)
{
    std::vector<std::pair<std::string, std::string>> problems;
    for (built_package const& bp : built) {
        std::map<std::string, fs::path> ran;
        for (built_slice const& s : bp.slices) ran.insert(s.output.undeclared.begin(), s.output.undeclared.end());
        if (ran.empty()) continue;
        std::string list;
        for (auto const& [name, found] : ran) list += (list.empty() ? "" : ", ") + name + " ('" + slashed(found) + "')";
        problems.emplace_back(bp.recipe_sha256, "the build of " + bp.library + (bp.tool ? " (a tool)" : "") + " ran programs of this machine that its recipe "
            + "does not declare in [toolchains]: " + list + "; declare each with the tool recipe that builds it ('default-recipe', "
            + "recipe-toml.md 13), so that the build takes a known version and not the machine's");
    }
    return problems;
}

std::vector<std::string> hidden_export_problems(resolution const& r, std::size_t configuration, std::span<built_package const> built)
{
    std::vector<std::string> problems;
    for (built_package const& bp : built) {
        if (bp.tool) continue;
        resolved_package const* p = r.find(bp.library, bp.target);
        if (!p) continue;
        for (built_slice const& s : bp.slices) {
            if (s.spec.linkage != "dynamic" || s.spec.headers) continue;
            auto const dep_slice = [&](resolved_package const& dp) -> built_slice const* {
                for (built_package const& other : built) {
                    if (other.tool || other.library != dp.library || other.target != bp.target) continue;
                    for (built_slice const& d : other.slices) {
                        if (d.spec.platform == s.spec.platform && d.spec.arch == s.spec.arch && d.spec.configuration == s.spec.configuration) return &d;
                    }
                }
                return nullptr;
            };
            if (configuration >= p->configurations.size()) continue;
            auto const archives = detail::hidden_archives(r, *p, configuration, bp.target, s.spec.platform, dep_slice);
            if (archives.empty()) continue;
            std::set<std::string> hidden;
            for (fs::path const& a : archives) {
                for (std::string& symbol : archive_symbols_of(a)) hidden.insert(std::move(symbol));
            }
            for (auto const& [name, lib] : s.output.libraries) {
                auto const runtime = s.output.runtimes.find(name);
                fs::path const file = runtime != s.output.runtimes.end() ? runtime->second : lib;
                binary_kind const kind = binary_kind_of(file);
                if (kind != binary_kind::elf_shared && kind != binary_kind::macho_dylib && kind != binary_kind::pe_dll) continue;
                std::vector<std::string> found;
                for (std::string const& symbol : exported_symbols_of(file)) {
                    if (hidden.contains(symbol)) found.push_back(symbol);
                }
                if (found.empty()) continue;
                std::string some;
                for (std::size_t i = 0; i < found.size() && i < 5; ++i) some += (i == 0 ? "" : ", ") + found[i];
                if (found.size() > 5) some += ", … (" + std::to_string(found.size()) + " in all)";
                problems.push_back("the dynamic library '" + name + "' of " + bp.library + " for " + slice_label(s.spec)
                    + " exports symbols of the static libraries inside it: " + some + "; its link did not get slice.toolchain.ldflags, which hide "
                    + "them, or its recipe exports them on purpose and says so with 'export = true' in [deps.<library>] (otok-toml.md 5.2)");
            }
        }
    }
    return problems;
}

std::string key_text(std::map<std::string, std::string> const& inputs)
{
    std::string text;
    for (auto const& [key, value] : inputs) text += key + " = " + value + "\n";
    return text;
}

std::vector<kept_log> find_build_logs(cache_store const& cache, std::string const& library)
{
    std::vector<kept_log> logs;
    std::error_code ec;
    auto const add = [&](fs::path const& dir, bool failed) {
        auto key = read_key(dir / "key.txt");
        if (key["library"] != library) return;
        for (char const* name : {"build.log", "patch.log"}) {
            fs::path const file = dir / name;
            if (!fs::is_regular_file(file, ec)) continue;
            logs.push_back({file, key["version"], key["slice"], key["configuration"], key["entry"], failed, fs::last_write_time(file, ec)});
        }
    };
    // a library's directory of builds/ holds its versions; failed/ every library's
    fs::path const builds = cache.root() / "builds" / path_from_utf8(library);
    for (auto const& version : fs::directory_iterator{builds, ec}) {
        for (auto const& slice : fs::directory_iterator{version.path() / "slices", ec}) add(slice.path(), false);
    }
    for (auto const& kept : fs::directory_iterator{cache.root() / "failed", ec}) {
        if (kept.is_directory(ec)) add(kept.path(), true);
    }
    std::ranges::sort(logs, [](kept_log const& a, kept_log const& b) { return a.time > b.time; });
    return logs;
}

result<std::string> meson_machine_file(slice_toolchain const& t, std::map<std::string, std::string> const& host, std::string const& pkg_config,
    std::map<std::string, std::vector<std::string>> const& binaries)
{
    // Meson's machine files have no escapes: a backslash is itself (C:\VS\cl.exe as it is), and a single quote can only be
    // inside '''…''', where backslashes are not themselves and which cannot end with a quote. What neither form holds is
    // refused (meson 1.12.1).
    std::optional<std::string> unwritable;
    auto const quoted = [&](std::string const& s) {
        if (s.find('\'') == std::string::npos) return "'" + s + "'";
        if (s.find('\\') != std::string::npos || s.ends_with('\'') || s.find("'''") != std::string::npos) unwritable = s;
        return "'''" + s + "'''";
    };
    auto const array = [&](std::vector<std::string> const& items) {
        std::string out;
        for (std::string const& item : items) out += (out.empty() ? "" : ", ") + quoted(item);
        return "[" + out + "]";
    };
    bool const cross = !host.empty();
    auto const system = host.find("system");
    bool const objc = system != host.end() && system->second == "darwin";  // Apple slices: Objective-C too

    std::string text = std::string{"# Generated by otok: the meson "} + (cross ? "cross" : "native") + " file of the slice.\n[binaries]\n";
    auto const binary = [&](std::string const& name, std::string const& program) {
        if (binaries.contains(name)) return;  // the target's
        if (!program.empty()) text += name + " = " + quoted(program) + "\n";
    };
    binary("c", t.cc);
    binary("cpp", t.cxx);
    if (objc) {
        binary("objc", t.cc);
        binary("objcpp", t.cxx);
    }
    if (t.arflags.empty() || binaries.contains("ar")) {
        binary("ar", t.ar);
    } else if (!t.ar.empty()) {
        // lib /Brepro: the archiver with its flags (build-lua-api.md 6.2)
        std::vector<std::string> ar{t.ar};
        ar.insert(ar.end(), t.arflags.begin(), t.arflags.end());
        text += "ar = " + array(ar) + "\n";
    }
    binary("strip", t.strip);
    binary("pkg-config", pkg_config);
    for (auto const& [name, program] : binaries) text += name + " = " + (program.size() == 1 ? quoted(program.front()) : array(program)) + "\n";

    // the flags here, not from the environment (build-lua-api.md 6.2)
    text += "\n[built-in options]\n";
    std::vector<std::pair<std::string, std::vector<std::string> const*>> meson_languages{{"c", &t.cflags}, {"cpp", &t.cxxflags}};
    if (objc) {
        meson_languages.emplace_back("objc", &t.cflags);
        meson_languages.emplace_back("objcpp", &t.cxxflags);
    }
    for (auto const& [name, flags] : meson_languages) text += name + "_args = " + array(*flags) + "\n";
    // meson escapes the $ of $ORIGIN for ninja and keeps it at install (build-lua-api.md 6.2)
    std::vector<std::string> link = t.ldflags;
    if (!t.rpath.empty()) link.push_back("-Wl,-rpath," + t.rpath);
    for (auto const& [name, flags] : meson_languages) text += name + "_link_args = " + array(link) + "\n";

    if (cross) {
        text += "\n[properties]\nneeds_exe_wrapper = true\n\n[host_machine]\n";
        for (auto const& [key, value] : host) text += key + " = " + quoted(value) + "\n";
    }
    if (unwritable) {
        return fail("a meson machine file cannot hold '" + *unwritable + "': it has a single quote and a backslash, ends with a quote or "
            "holds three of them");
    }
    return text;
}

builder::builder(resolution const& r, manifest const& m, lock_file const& lock, fs::path project_dir,
    std::map<std::string, package_inputs> inputs, std::span<build_target* const> targets, cache_store& cache, build_settings settings,
    std::ostream& progress)
    : r_{r}, m_{m}, lock_{lock}, project_dir_{std::move(project_dir)}, inputs_{std::move(inputs)}, targets_{targets}, cache_{cache},
      settings_{std::move(settings)}, progress_{progress}
{
    // a directory of its own among the builds of the cache's sessions (otok publish builds projects at once, whose work
    // directories have the same names): a number, two characters of the paths the build sees
    static std::atomic<unsigned> builders{0};
    work_root_ = cache_.builds() / std::to_string(++builders);
}

namespace {

std::atomic<bool> exit_checks_skipped{false};

}

void skip_sandbox_exit_checks() noexcept
{
    exit_checks_skipped = true;
}

builder::~builder()
{
    join_pushes();
    std::error_code ec;
    fs::remove_all(long_path(work_root_), ec);
    for (fs::path const& d : drives_) virtual_drives::release(d);
}

namespace {

build_target* target_of_platform(std::span<build_target* const> targets, std::string const& platform)
{
    for (build_target* t : targets) {
        if (t->info().find_platform(platform)) return t;
    }
    return nullptr;
}

// The target that builds a slice: of its platform, or the one whose tool slices it is (`native` for Android, docs/PLAN.md
// decision 56).
build_target* target_of_slice(std::span<build_target* const> targets, slice_spec const& spec)
{
    if (build_target* t = target_of_platform(targets, spec.platform)) return t;
    build_target* found = nullptr;
    for (build_target* t : targets) {
        if (t->info().tool_platform == spec.platform) found = t;
    }
    return found;
}

// The path as the kernel compares it; nothing when it is not there.
std::optional<fs::path> resolved_path(fs::path const& p)
{
    std::error_code ec;
    fs::path r = fs::canonical(p, ec);
    if (ec) return std::nullopt;
    return r;
}

bool is_within(fs::path const& p, fs::path const& dir)
{
    auto const [d, q] = std::mismatch(dir.begin(), dir.end(), p.begin(), p.end());
    return d == dir.end();
}

// A task of the build: one entry of one slice.
struct slice_task
{
    resolved_package const* p = nullptr;
    bool tool = false;
    slice_spec spec;
    build_entry entry = build_entry::build;
    std::string id;
    std::string tools;                      // the id of the recipe's build_tools entry; empty: none
    // the headers slice (recipe-toml.md 11.3): the ids and specs of the slices of the package it is given as
    std::vector<std::pair<std::string, slice_spec>> aliases{};
};

// The environment of a slice for `when = { environment }` (recipe-toml.md 9.1); null for a target without environments.
build_environment const* environment_of(slice_spec const& spec) noexcept
{
    return spec.environment.compiler.empty() ? nullptr : &spec.environment;
}

// "a/native-x86_64", "a/native-x86_64/debug", "tool:gen/native-x86_64", "a/native-x86_64/build_tools", "a/headers".
std::string slice_id(std::string const& library, bool tool, slice_spec const& spec, build_entry entry = build_entry::build)
{
    return package_key(library, tool) + "/" + slice_name(spec) + (spec.both ? "/both" : spec.configuration == "debug" && !spec.headers ? "/debug" : "")
        + (entry == build_entry::build_tools ? "/build_tools" : "");
}

// A dependency of a slice through the builder's drives (core/virtual_drives), each configuration's slice too.
void shorten_dependency(slice_dependency& d)
{
    d.prefix = virtual_drives::to_virtual(d.prefix);
    d.include = virtual_drives::to_virtual(d.include);
    for (auto& [name, lib] : d.libraries) lib = virtual_drives::to_virtual(lib);
    for (fs::path& dir : d.lib_dirs) dir = virtual_drives::to_virtual(dir);
    d.bin = virtual_drives::to_virtual(d.bin);
    for (auto& [name, of] : d.configurations) {
        slice_dependency shortened = *of;
        shorten_dependency(shortened);
        of = std::make_shared<slice_dependency const>(std::move(shortened));
    }
}

// ASCII letters in lower case: paths compared as Windows writes them in either case.
std::string ascii_lower(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// The id of the headers slice of a package (recipe-toml.md 11.3).
std::string headers_slice_id(std::string const& library)
{
    return package_key(library, false) + "/headers";
}

// Whether a target package is built from one headers slice (recipe-toml.md 11.3): the products whose `when` holds are all
// of headers only, unless the recipe says `headers-slice = false`; with `headers-slice = true`, a product holding libraries
// is an error.
result<bool> builds_headers_slice(resolved_package const& p, std::size_t configuration)
{
    recipe const& rec = *p.chosen.recipe;
    if (rec.headers_slice == false) return false;
    bool any = false;
    for (product const& prod : rec.products) {
        if (prod.when && !condition_holds(*prod.when, p.configurations[configuration].options, p.target, "")) continue;
        any = true;
        if (prod.headers_only()) continue;
        if (rec.headers_slice == true) {
            return fail("'headers-slice' in its recipe is true, but its product '" + prod.name + "' holds libraries on '" + p.target
                + "' (recipe-toml.md 11.3)");
        }
        return false;
    }
    return any;
}

// The environment of processes in the headers slice (build-lua-api.md 3.5): the target's, without its compilers and flags.
env_vars headers_slice_env(env_vars env)
{
    for (char const* name : {"CC", "CXX", "AR", "RANLIB", "STRIP", "NM", "LD", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS"}) {
        remove_variable(env, name);
    }
    return env;
}

}

std::expected<std::vector<built_package>, std::vector<error>> builder::build_all()
{
    using failure = std::unexpected<std::vector<error>>;
    auto const failed = [](std::string message) { return failure{std::vector<error>{error{std::move(message)}}}; };
    std::size_t const c = settings_.configuration;
    profile const* const pr = c > 0 ? &m_.profiles[c - 1] : nullptr;

    // The tool slice is the machine's, built by the target of its system (otok-toml.md 7) in tool-build-on's environment, a
    // tool package in its graph's; tools are release and static whatever the project builds (docs/PLAN.md decision 31).
    build_target* const tool_target = host_target(targets_);
    if (tool_target) {
        tool_slice_ = slice_spec{tool_target->info().tool_platform, tool_target->tool_arch(), "", "release", "static"};
        tool_slice_->environment = m_.tool_environment(tool_target->info());  // otok-toml.md 3, 7
    }
    // short drive letters for the cache and the work directories (core/virtual_drives, docs/PLAN.md open item 23), with
    // otok-sandbox.dll, which gives the device map to the children of the build's programs
    if (settings_.virtual_paths && settings_.sandbox.kind == host_sandbox::mechanism::appcontainer && !settings_.sandbox.program.empty()) {
        std::error_code ec;
        fs::create_directories(cache_.builds(), ec);
        auto const cache_drive = virtual_drives::enable().and_then([&] { return virtual_drives::drive_for(cache_.root()); });
        if (cache_drive) drives_.push_back(*cache_drive);
        auto const drive = cache_drive.and_then([&](fs::path const&) { return virtual_drives::drive_for(cache_.builds()); });
        if (drive) drives_.push_back(builds_drive_ = *drive);
        else say("warning: the paths of the builds are not shortened: " + drive.error().message);
    }
    if (auto ok = grant_cache_to_sandbox(); !ok) return failed(ok.error().message);
    // the environment this machine builds each target of the project in (otok-toml.md 4.9)
    std::map<std::string, build_environment, std::less<>> environments;
    for (target_settings const& ts : m_.targets) {
        for (build_target* t : targets_) {
            if (t->info().name != ts.target) continue;
            auto e = machine_environment_of(*t, ts.build_on);
            if (!e) return failed(e.error().message);
            environments.emplace(ts.target, std::move(*e));
        }
    }

    // a library of products never depends on a tree: its products would hold libraries the consumer gets only from the
    // tree's own CMake (recipe-toml.md 3.2)
    for (resolved_package const& p : r_.packages) {
        if (p.chosen.recipe->tree) continue;
        for (std::string const& d : p.dependencies) {
            resolved_package const* dp = r_.find(d, p.target);
            if (dp && dp->chosen.recipe->tree) {
                return failed(p.library + " depends on " + d + ", whose recipe gives its tree (consumer = \"tree\"); only recipes of trees "
                    "depend on trees (recipe-toml.md 3.2)");
            }
        }
    }

    // dependencies before dependents, tool packages first; only the tool packages some build uses: not those of
    // toolchains found installed (recipe-toml.md 13.1)
    std::vector<std::pair<resolved_package const*, bool>> order;
    std::set<std::string> visited;
    auto visit = [&](auto& self, resolved_package const& p, bool tool) -> void {
        if (!visited.insert(package_key(p.id, tool)).second) return;
        for (std::string const& d : p.dependencies) {
            if (resolved_package const* dp = tool ? r_.find_tool(d) : r_.find(d, p.target)) self(self, *dp, tool);
        }
        for (std::string const& d : p.tool_dependencies) {
            if (resolved_package const* dp = r_.find_tool(d)) self(self, *dp, true);
        }
        order.emplace_back(&p, tool);
    };
    for (resolved_package const& p : r_.packages) {
        if (p.configurations[c].platforms.empty()) continue;
        for (std::string const& d : p.tool_dependencies) {
            if (resolved_package const* dp = r_.find_tool(d)) visit(visit, *dp, true);
        }
    }
    for (resolved_package const& p : r_.packages) visit(visit, p, false);
    for (dependency const& d : m_.tool_deps) {
        if (!settings_.tool_roots) break;
        if (resolved_package const* dp = r_.find_tool(d.library)) visit(visit, *dp, true);
    }
    for (auto const& [library, id] : r_.delivered_tools) {
        if (resolved_package const* dp = r_.find_tool(id)) visit(visit, *dp, true);
    }

    // the tasks, each after the ones it needs (docs/PLAN.md decision 20)
    std::vector<slice_task> tasks;
    std::vector<executor_task> graph;
    std::map<std::string, std::size_t> index;                   // slice id → task
    std::map<std::string, std::vector<std::string>> slices_of;  // package key → ids of its build entries
    std::vector<built_package> packages;
    std::vector<std::pair<std::size_t, resolved_package const*>> delivering;  // packages of recipes that deliver their source (recipe-toml.md 12.1)
    auto const add = [&](slice_task t, std::vector<std::size_t> after) {
        index.emplace(t.id, tasks.size());
        tasks.push_back(std::move(t));
        graph.push_back({std::move(after), {}});
    };
    for (auto const& [p, tool] : order) {
        package_configuration const& pc = p->configurations[c];
        if (pc.platforms.empty()) continue;
        auto recipe_sha256 = recipe_hash(*p, tool);
        if (!recipe_sha256) return failed(p->library + ": " + recipe_sha256.error().message);
        packages.push_back({p->library, tool, *recipe_sha256, {}, {}, {}});
        packages.back().target = p->target;
        packages.back().id = p->id;
        if (auto const in = inputs_.find(package_key(p->id, tool)); in != inputs_.end()) {
            packages.back().recipe_dir = in->second.recipe_dir;
            packages.back().source = in->second.source;
        }
        if (!tool) packages.back().cmake = p->chosen.recipe->cmake;
        if (dependency const* entry = tool ? nullptr : m_.find_dep(p->library)) {
            packages.back().bundle_data = entry->bundle_data;
            // the project's names of the library's CMake packages (otok-toml.md 6, 4.12), over the products of its recipe
            if (entry->cmake) {
                for (std::string const& product : cmake_products(*entry->cmake)) {
                    if (std::ranges::find(p->chosen.recipe->products, product, &product::name) == p->chosen.recipe->products.end()) {
                        return failed("'cmake' in deps." + p->library + " names the product '" + product + "', which the recipe of "
                            + p->library + " does not have");
                    }
                }
                if (p->chosen.recipe->delivers_sources && !entry->cmake->empty()) {
                    return failed("'cmake' in deps." + p->library + ": the recipe of " + p->library
                        + " delivers its source, whose products have no CMake targets");
                }
                packages.back().cmake = *entry->cmake;
            }
        }
        if (!tool && p->chosen.recipe->products.empty() && !p->chosen.recipe->tree && !p->chosen.recipe->programs.empty()) {
            return failed(p->library + ": a tool recipe without products can only be a tool dependency (recipe-toml.md 3.1)");
        }
        // a tool recipe without products whose conditions all fail builds nothing at all (recipe-toml.md 3.1); one with products
        // is there as a library another tool links
        if (tool && p->chosen.recipe->products.empty() && !p->chosen.recipe->tree && !p->chosen.recipe->programs.empty()
            && programs_on(*p->chosen.recipe, pc.options, p->target).empty()) {
            std::string conditions;
            for (tool_program const& program : p->chosen.recipe->programs) {
                conditions += (conditions.empty() ? "'" : ", '") + program.program + "' when " + condition_text(*program.when);
            }
            return failed("the tool " + p->library + " " + p->chosen.recipe->version->str() + " builds no program with these options, and its recipe has no "
                "products: it builds " + conditions + " ([tool-deps." + p->library + "] options)");
        }
        // nothing to build: the target packages the patched source (recipe-toml.md 12.1)
        if (p->chosen.recipe->delivers_sources) {
            if (tool) return failed(p->library + ": a recipe that delivers its source cannot be a tool dependency");
            delivering.emplace_back(packages.size() - 1, p);  // prepared once its source is fetched (cache.md 12.2)
            continue;
        }

        std::vector<slice_spec> specs;
        if (tool) {
            if (!tool_target) return failed("no target of this project can build the tool package '" + p->library + "'");
            // in the environment of its graph: tool-build-on's, or another its recipe builds in (docs/PLAN.md decision 86)
            specs.push_back(*tool_slice_);
            specs.back().environment = r_.tool_graphs[p->graph].environment;
            // static unless the resolution took dynamic for it (otok-toml.md 7, docs/PLAN.md decision 158)
            if (auto const it = pc.linkage.find(tool_slice_->platform); it != pc.linkage.end()) specs.back().linkage = it->second;
        } else {
            for (std::string const& platform : pc.platforms) {
                build_target* target = target_of_platform(targets_, platform);
                if (!target) return failed("building for platform '" + platform + "' is not implemented in this otok");
                target_info const& info = target->info();
                platform_info const& pi = *info.find_platform(platform);
                auto const ts = std::ranges::find(m_.targets, info.name, &target_settings::target);
                std::vector<std::string> archs = pi.architectures;
                auto deployment = ts != m_.targets.end() ? ts->deployment : decltype(ts->deployment){};
                if (ts != m_.targets.end()) {
                    if (auto it = ts->architectures.find(platform); it != ts->architectures.end()) archs = it->second;
                }
                if (pr) {
                    if (auto it = pr->targets.find(info.name); it != pr->targets.end()) {
                        if (auto a = it->second.architectures.find(platform); a != it->second.architectures.end()) archs = a->second;
                        for (auto const& [key, value] : it->second.deployment) deployment.insert_or_assign(key, value);
                    }
                }
                std::string version;
                for (std::string const& key : pi.deployment_keys) {
                    if (auto it = deployment.find(key); it != deployment.end() && version.empty()) version = it->second;
                }
                std::vector<std::string> const configurations = ts != m_.targets.end() ? build_configurations(*ts, pr) : std::vector<std::string>{"release"};
                // the resolution's: the project's choice, the dependents' request or the target tables' (otok-toml.md 5)
                auto const resolved_linkage = pc.linkage.find(platform);
                std::string const linkage = resolved_linkage != pc.linkage.end() ? resolved_linkage->second : linkage_of(m_, pr, p->library, info);
                std::map<std::string, std::string, std::less<>> choices;
                for (target_choice const& tc : info.choices) choices.emplace(tc.key, tc.values.front());
                if (ts != m_.targets.end()) {
                    for (auto const& [key, value] : ts->choices) choices.insert_or_assign(key, value);
                }
                auto const machine = environments.find(info.name);
                build_environment environment = machine != environments.end() ? machine->second : build_environment{};
                // a package of a recipe that does not build in the graph's environment: in its own, of the same system and ABI
                // (otok-toml.md 4.9, docs/PLAN.md decision 91)
                if (!environment.compiler.empty() && !p->environment.compiler.empty() && p->environment.compiler != environment.compiler) {
                    environment.compiler = p->environment.compiler;
                    if (auto found = target->find_compiler(environment); !found) return failed(p->library + ": " + found.error().message);
                }
                for (std::string const& configuration : configurations) {
                    for (std::string const& arch : archs) {
                        specs.push_back({platform, arch, version, configuration, linkage, choices, environment});
                    }
                }
            }
        }

        // every slice needs the tool packages its recipe uses
        std::vector<std::size_t> tool_after;
        for (std::string const& d : p->tool_dependencies) {
            for (std::string const& id : slices_of[package_key(d, true)]) tool_after.push_back(index.at(id));
        }
        // a package of products of headers only: one slice, given as every slice of the package; no build_tools
        // (recipe-toml.md 11.3)
        auto const headers = tool || specs.empty() ? result<bool>{false} : builds_headers_slice(*p, c);
        if (!headers) return failed(p->library + ": " + headers.error().message);
        if (*headers) {
            slice_spec one = specs.front();  // its target and environment, for the environment of processes
            one.headers = true;
            one.configuration = "release";
            std::vector<std::size_t> after = tool_after;
            for (std::string const& d : p->dependencies) {
                resolved_package const* dp = r_.find(d, p->target);
                if (!dp) continue;
                if (auto it = index.find(headers_slice_id(dp->id)); it != index.end()) after.push_back(it->second);
            }
            std::string const id = headers_slice_id(p->id);
            headers_packages_.insert(package_key(p->id, false));
            slice_task task{p, false, one, build_entry::build, id, {}};
            std::size_t const at = tasks.size();
            add(std::move(task), std::move(after));
            for (slice_spec const& spec : specs) {
                std::string const alias = slice_id(p->id, false, spec);
                index.emplace(alias, at);
                slices_of[package_key(p->id, false)].push_back(alias);
                tasks[at].aliases.emplace_back(alias, spec);
            }
            continue;
        }
        // build_tools first, once, on the tool slice (build-lua-api.md 2); also for a tool package, whose build runs in the
        // tool slice too (boost for MSVC builds b2 there)
        std::string tools;
        {
            auto const in = inputs_.find(package_key(p->id, tool));
            if (in == inputs_.end()) return failed(p->library + ": its inputs were not fetched");
            auto defined = script_defines(in->second.recipe_dir / "build.lua", p->library + "/build.lua", "build_tools");
            if (!defined) return failure{std::vector<error>{defined.error()}};
            if (*defined) {
                if (!tool_target) return failed(p->library + ": no target of this project can run build_tools");
                tools = slice_id(p->id, tool, *tool_slice_, build_entry::build_tools);
                add({p, tool, *tool_slice_, build_entry::build_tools, tools, {}}, tool_after);
            }
        }
        // a tree package of both configurations, on a target that builds them in one slice: one slice of both for each
        // platform and architecture, given as the slice of each (build-lua-api.md 3.6)
        std::vector<std::pair<slice_spec, std::vector<slice_spec>>> built_as;  // a slice, and the slices it is given as
        build_target const* const of_specs = specs.empty() ? nullptr : target_of_slice(targets_, specs.front());
        bool const both = !tool && p->chosen.recipe->tree && of_specs && of_specs->info().both_configurations;
        for (slice_spec const& spec : specs) {
            auto const debug = std::ranges::find_if(specs, [&](slice_spec const& s) {
                return s.platform == spec.platform && s.arch == spec.arch && s.configuration == "debug";
            });
            if (both && spec.configuration == "release" && debug != specs.end()) {
                slice_spec one = spec;
                one.both = true;
                built_as.emplace_back(one, std::vector<slice_spec>{spec, *debug});
            } else if (!(both && spec.configuration == "debug" && std::ranges::any_of(specs, [&](slice_spec const& s) {
                           return s.platform == spec.platform && s.arch == spec.arch && s.configuration == "release";
                       }))) {
                built_as.emplace_back(spec, std::vector<slice_spec>{});
            }
        }
        for (auto const& [spec, aliases] : built_as) {
            std::vector<std::size_t> after = tool_after;
            if (!tools.empty()) after.push_back(index.at(tools));
            for (std::string const& d : p->dependencies) {
                resolved_package const* dp = tool ? r_.find_tool(d) : r_.find(d, p->target);
                if (!dp) continue;
                for (slice_spec const& of : aliases.empty() ? std::vector<slice_spec>{spec} : aliases) {
                    if (auto it = index.find(slice_id(dp->id, tool, of)); it != index.end()) after.push_back(it->second);
                }
            }
            std::string const id = slice_id(p->id, tool, spec);
            if (aliases.empty()) slices_of[package_key(p->id, tool)].push_back(id);  // else the slices it is given as
            std::size_t const at = tasks.size();
            add({p, tool, spec, build_entry::build, id, tools}, std::move(after));
            for (slice_spec const& alias : aliases) {
                std::string const alias_id = slice_id(p->id, tool, alias);
                index.emplace(alias_id, at);
                slices_of[package_key(p->id, tool)].push_back(alias_id);
                tasks[at].aliases.emplace_back(alias_id, alias);
            }
        }
    }

    // The keys of every slice before anything is fetched or built (cache.md 12.2), in the order of the tasks: each after the
    // ones it needs. A slice whose key cannot be planned fails with the same error when it runs.
    std::vector<std::optional<slice_plan>> plans(tasks.size());
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        slice_task const& t = tasks[i];
        std::optional<dependency_key> tools;
        if (!t.tools.empty()) {
            auto const it = planned_.find(t.tools);
            if (it == planned_.end()) continue;
            tools = it->second;
        }
        auto plan = plan_slice(*t.p, t.tool, t.spec, t.entry, tools, [&](std::string const& id) -> std::optional<dependency_key> {
            auto const it = planned_.find(id);
            return it == planned_.end() ? std::nullopt : std::optional{it->second};
        });
        if (!plan) continue;
        // a dev slice's key comes from its output (otok-dev-toml.md 4): its dependents' are not known before
        dependency_key const key{plan->hex, plan->defines, plan->known && !plan->dev, plan->local};
        planned_.insert_or_assign(t.id, key);
        for (auto const& [alias, spec] : t.aliases) planned_.insert_or_assign(alias, key);
        plans[i] = std::move(*plan);
    }
    // where each comes from: the local cache, a store of the shared build cache, or a build (cache.md 12.2)
    using where = located_slice::where;
    std::vector<where> from(tasks.size(), where::build);
    std::vector<std::string> store_of(tasks.size());
    std::error_code ec;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        if (!plans[i] || plans[i]->dev || !plans[i]->known) continue;
        if (fs::exists(long_path(plans[i]->entry), ec)) {
            from[i] = where::local;
            continue;
        }
        if (!plans[i]->from_stores) continue;
        for (build_cache_use const& s : settings_.stores) {
            auto found = s.store.lookup(plans[i]->hex);
            if (!found) {
                say("warning: " + found.error().message);
                continue;
            }
            if (*found) {
                from[i] = where::store;
                store_of[i] = s.store.url();
                break;
            }
        }
    }
    // the slices needed: those of the target packages, the tools delivered or built for themselves, and what a slice built
    // here needs; the tools of slices found in a cache are not (cache.md 12.2)
    std::set<std::string> root_tools;
    for (auto const& [library, id] : r_.delivered_tools) {
        if (resolved_package const* dp = r_.find_tool(id)) root_tools.insert(package_key(dp->id, true));
    }
    for (dependency const& d : m_.tool_deps) {
        if (!settings_.tool_roots) break;
        if (resolved_package const* dp = r_.find_tool(d.library)) root_tools.insert(package_key(dp->id, true));
    }
    std::vector<char> needed(tasks.size(), 0);
    std::vector<std::size_t> pending;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        slice_task const& t = tasks[i];
        if (t.entry != build_entry::build || (t.tool && !root_tools.contains(package_key(t.p->id, true)))) continue;
        needed[i] = 1;
        pending.push_back(i);
    }
    while (!pending.empty()) {
        std::size_t const i = pending.back();
        pending.pop_back();
        if (from[i] != where::build) continue;
        for (std::size_t const j : graph[i].after) {
            if (needed[j]) continue;
            needed[j] = 1;
            pending.push_back(j);
        }
    }

    // otok cache status, otok cache push: where each slice comes from, nothing fetched or built
    if (settings_.locate_only) {
        std::vector<error> errors;
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            slice_task const& t = tasks[i];
            recipe const& rec = *t.p->chosen.recipe;
            located_slice l;
            l.library = t.p->library;
            l.id = t.p->id;
            l.version = rec.version->str();
            l.revision = rec.revision;
            l.tool = t.tool;
            l.build_tools = t.entry == build_entry::build_tools;
            l.spec = t.spec;
            if (!plans[i]) {
                // the error of its own plan; one of its build_tools entry is that entry's
                if (!t.tools.empty() && !planned_.contains(t.tools)) continue;
                auto again = plan_slice(*t.p, t.tool, t.spec, t.entry, std::nullopt, [&](std::string const& id) -> std::optional<dependency_key> {
                    auto const it = planned_.find(id);
                    return it == planned_.end() ? std::nullopt : std::optional{it->second};
                });
                if (!again) errors.push_back(again.error());
                continue;
            }
            l.dev = plans[i]->dev || !plans[i]->known;
            if (!l.dev) l.key = plans[i]->hex;
            l.entry = plans[i]->entry;
            l.from = from[i];
            l.store = store_of[i];
            l.local_input = plans[i]->local;
            l.reproducible = plans[i]->profile.reproducible;
            l.licenses = !l.dev && fs::is_directory(long_path(plans[i]->entry / "licenses"), ec);
            settings_.locate_only->push_back(std::move(l));
        }
        if (!errors.empty()) return failure{std::move(errors)};
        return std::vector<built_package>{};
    }

    // the inputs of the slices built here alone (cache.md 12.2), and of the packages whose slices an earlier otok made
    // without licenses/ (cache.md 7.1) or that deliver their source (recipe-toml.md 12.1), for packaging
    std::set<std::string> fetching;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        if (needed[i] && from[i] == where::build) fetching.insert(package_key(tasks[i].p->id, tasks[i].tool));
    }
    for (built_package const& bp : packages) {
        if (bp.tool) continue;
        for (std::string const& id : slices_of[package_key(bp.id, false)]) {
            std::size_t const i = index.at(id);
            if (from[i] == where::local && !fs::is_directory(long_path(plans[i]->entry / "licenses"), ec)) fetching.insert(package_key(bp.id, false));
        }
    }
    for (auto const& [d, p] : delivering) fetching.insert(package_key(packages[d].id, false));
    if (settings_.fetch) {
        std::lock_guard lock{fetch_mutex_};
        if (auto ok = settings_.fetch(fetching, inputs_); !ok) return failed(ok.error().message);
        fetched_.insert(fetching.begin(), fetching.end());
    }
    for (built_package& bp : packages) {
        if (auto const in = inputs_.find(package_key(bp.id, bp.tool)); in != inputs_.end()) bp.source = in->second.source;
    }
    for (auto const& [d, p] : delivering) {
        if (auto ok = prepare_sources(*p, packages[d]); !ok) return failed(ok.error().message);
    }

    // what the toolchains of the slices need outside the cache, readable to the AppContainer before any build starts, not
    // when a slice in the middle comes to it (docs/PLAN.md decision 109); a slice whose toolchain fails says so itself
    if (settings_.isolation == build_isolation::sandbox && settings_.sandbox.kind == host_sandbox::mechanism::appcontainer) {
        // the targets keep what they discover: a profile per task costs little
        std::vector<std::pair<fs::path, std::string>> reads;
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            if (!needed[i] || from[i] != where::build) continue;
            slice_task const& t = tasks[i];
            build_target* target = target_of_slice(targets_, t.spec);
            if (!target) continue;
            result<toolchain_profile> profile = fail("");
            {
                std::lock_guard lock{mutex_};
                profile = target->profile(t.spec);
            }
            if (!profile) continue;
            for (fs::path const& p : profile->read_paths) {
                reads.emplace_back(p, "the toolchain of '" + target->info().name + "' (" + profile->description + ")");
            }
        }
        if (auto ok = check_sandbox_reads(reads); !ok) return failed(ok.error().message);
    }

    broker_ = settings_.broker;
    if (!broker_) {
        own_broker_ = std::make_unique<job_broker>(settings_.jobs, cache_.tmp());
        broker_ = own_broker_.get();
    }
    for (auto const& [package, ids] : slices_of) {
        std::set<std::size_t> counted;
        for (std::string const& id : ids) {
            if (std::size_t const i = index.at(id); needed[i]) counted.insert(i);
        }
        slices_done_.emplace(package, std::pair<std::size_t, std::size_t>{0, counted.size()});
    }
    // each task once, by the executor when it is needed, or by a slice that finds it needs it (find_built of build_slice)
    task_of_ = index;
    task_runs_.clear();
    task_mutexes_.clear();
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        task_mutexes_.push_back(std::make_unique<std::mutex>());
        task_runs_.push_back([this, i, &t = tasks[i]]() -> result<void> {
            std::lock_guard held{*task_mutexes_[i]};
            {
                std::lock_guard lock{mutex_};
                if (built_.contains(t.id)) return {};
            }
            built_slice const* tools = nullptr;
            if (!t.tools.empty()) {
                if (auto ok = ensure_built(t.tools); !ok) return ok;
                std::lock_guard lock{mutex_};
                tools = &built_.at(t.tools);
            }
            auto s = build_slice(*t.p, t.tool, t.spec, t.entry, tools);
            if (!s) return std::unexpected{s.error()};
            std::lock_guard lock{mutex_};
            // the headers slice is every slice of its package, under their specs (recipe-toml.md 11.3)
            for (auto const& [alias, spec] : t.aliases) {
                built_slice as = *s;
                as.spec = spec;
                built_.insert_or_assign(alias, std::move(as));
            }
            built_.insert_or_assign(t.id, std::move(*s));
            return {};
        });
        graph[i].run = [this, i, need = needed[i] != 0](std::size_t) -> result<void> { return need ? task_runs_[i]() : result<void>{}; };
    }
    // the output of builds one after another (docs/PLAN.md decision 59); each still has every job of the jobserver
    bool const one_at_a_time = settings_.verbosity >= 2;
    if (one_at_a_time && settings_.jobs > 1) {
        say("note: -vv builds one slice at a time, so that their output does not interleave; each still runs " + std::to_string(settings_.jobs) + " jobs");
    }
    auto errors = run_tasks(graph, *broker_, one_at_a_time ? 1 : std::numeric_limits<std::size_t>::max());
    task_runs_.clear();  // they refer to `tasks`
    join_pushes();
    if (!errors.empty()) {
        // once each: the slices under way when one fails can fail alike (a host without a sandbox fails them all)
        std::set<std::string> seen;
        std::erase_if(errors, [&seen](error const& e) { return !seen.insert(e.message).second; });
        return failure{std::move(errors)};
    }

    for (built_package& bp : packages) {
        // a tool package that no slice built here needed has none (cache.md 12.2)
        for (std::string const& id : slices_of[package_key(bp.id, bp.tool)]) {
            if (auto const it = built_.find(id); it != built_.end()) bp.slices.push_back(it->second);
        }
        if (bp.slices.empty()) continue;
        // every slice returns the same libraries (build-lua-api.md 8)
        auto const names = [](built_slice const& x) {
            std::vector<std::string> n;
            for (auto const& [name, path] : x.output.libraries) n.push_back(name);
            return n;
        };
        for (built_slice const& s : bp.slices) {
            if (names(s) != names(bp.slices.front())) {
                std::string a, b;
                for (std::string const& n : names(bp.slices.front())) a += (a.empty() ? "" : ", ") + n;
                for (std::string const& n : names(s)) b += (b.empty() ? "" : ", ") + n;
                return failed(bp.library + ": the slices return different libraries: " + slice_name(bp.slices.front().spec) + " {" + a + "}, "
                    + slice_name(s.spec) + " {" + b + "}");
            }
        }
    }
    return packages;
}

result<fs::path> builder::toolchain_program(resolved_package const& tool_package, std::string const& name)
{
    recipe const& rec = *tool_package.chosen.recipe;
    if (std::ranges::find(rec.toolchains, name, &toolchain_requirement::name) == rec.toolchains.end()) {
        return fail("'" + name + "' is not in [toolchains] of its recipe");
    }
    auto const edge = std::ranges::find_if(rec.tool_dependencies, [&](recipe_dependency const& d) { return std::ranges::find(d.programs, name) != d.programs.end(); });
    if (edge != rec.tool_dependencies.end()) {
        auto const i = static_cast<std::size_t>(edge - rec.tool_dependencies.begin());
        if (i >= tool_package.tool_edges.size() || tool_package.tool_edges[i].empty()) return fail("its recipe was not resolved");
        std::string const id = slice_id(tool_package.tool_edges[i], true, *tool_slice_);
        // the tool slice of a script taken from a cache did not need its interpreter, which is built (or taken) now (cache.md 12.2)
        if (auto ok = ensure_built(id); !ok) return fail("its recipe was not built: " + ok.error().message);
        std::lock_guard lock{mutex_};
        auto const built = built_.find(id);
        if (built == built_.end()) return fail("its recipe was not built");
        auto const program = built->second.output.programs.find(name);
        if (program == built->second.output.programs.end()) return fail("its recipe builds no program '" + name + "'");
        if (built->second.output.interpreters.contains(name)) return fail("it is a script itself");
        return program->second;
    }
    // found installed when the tool package was checked, on the target of the tool slice
    for (build_target* t : targets_) {
        if (t->info().tool_platform != tool_slice_->platform) continue;
        auto const chosen = settings_.toolchains.find(toolchain_choice_key(t->info().name, package_key(tool_package.library, true)));
        if (chosen == settings_.toolchains.end()) continue;
        if (auto const found = chosen->second.find(name); found != chosen->second.end()) return found->second.program;
    }
    return fail("it was not found");
}

compile_flags builder::project_flags(std::string const& library, bool tool, std::string const& target) const
{
    compile_flags out;
    auto const add = [&out](compile_flags const& f) {
        out.cflags.insert(out.cflags.end(), f.cflags.begin(), f.cflags.end());
        out.cxxflags.insert(out.cxxflags.end(), f.cxxflags.begin(), f.cxxflags.end());
        out.ldflags.insert(out.ldflags.end(), f.ldflags.begin(), f.ldflags.end());
    };
    std::size_t const c = settings_.configuration;
    profile const* const pr = c > 0 ? &m_.profiles[c - 1] : nullptr;
    // the target table's: not for tool dependencies, which run on the build machine
    if (!tool) {
        auto const ts = std::ranges::find(m_.targets, target, &target_settings::target);
        if (ts != m_.targets.end()) add(ts->flags);
        if (pr) {
            if (auto it = pr->targets.find(target); it != pr->targets.end()) add(it->second.flags);
        }
    }
    auto const& deps = tool ? m_.tool_deps : m_.deps;
    auto const dep = std::ranges::find(deps, library, &dependency::library);
    if (dep != deps.end()) add(dep->flags);
    if (pr) {
        auto const& overrides = tool ? pr->tool_deps : pr->deps;
        if (auto it = overrides.find(library); it != overrides.end()) add(it->second.flags);
    }
    return out;
}

std::string builder::slice_done(std::string const& library, bool tool, build_entry entry)
{
    if (entry != build_entry::build) return {};
    std::lock_guard lock{mutex_};
    auto const it = slices_done_.find(package_key(library, tool));
    if (it == slices_done_.end()) return {};
    auto& [done, total] = it->second;
    ++done;
    return total > 1 ? ", " + std::to_string(done) + " of " + std::to_string(total) + " slices" : std::string{};
}

void builder::say(std::string const& line)
{
    std::lock_guard lock{mutex_};
    progress_ << line << "\n" << std::flush;
}

result<std::vector<std::string>> builder::sandbox_command_of(fs::path const& work, fs::path const& recipe_dir, std::vector<fs::path> const& read_paths,
    std::vector<fs::path> const& cache_entries, fs::path const& jobserver_fifo) const
{
    // the kernel compares resolved paths
    auto const resolved = resolved_path;
    sandbox_spec spec;
    spec.writable.push_back(work);
    if (!jobserver_fifo.empty()) {
        if (auto fifo = resolved(jobserver_fifo)) spec.writable_files.push_back(*fifo);
    }
    for (fs::path const& d : settings_.denied_reads) {
        if (auto r = resolved(d)) spec.denied_reads.push_back(*r);
    }
    for (fs::path const& d : {cache_.root(), recipe_dir}) {
        if (auto r = resolved(d)) spec.readable.push_back(*r);
    }
    for (fs::path const& d : read_paths) {
        if (auto r = resolved(d)) spec.readable.push_back(*r);
    }
    // otok itself runs the compilers of tools without the jobserver (build-lua-api.md 6.2)
    if (!settings_.launcher.empty()) {
        if (auto r = resolved(settings_.launcher)) spec.readable.push_back(*r);
    }
    fs::path const file = work / "sandbox.sb";
    if (settings_.sandbox.kind == host_sandbox::mechanism::seatbelt) {
        if (auto ok = write_file_atomic(file, seatbelt_profile(spec)); !ok) return std::unexpected{ok.error()};
    }
    // an AppContainer reaches what the ACLs grant it (docs/PLAN.md decision 103): entries that stay and are inherited, so
    // only in otok's cache and on otok itself; the rest (Visual Studio, the Windows Kits, LLVM in Program Files) the
    // container reads already, or a build's refusals in sandbox.log name it
    if (settings_.sandbox.kind == host_sandbox::mechanism::appcontainer) {
        sandbox_spec granted = spec;
        auto const root = resolved(cache_.root());
        auto const launcher = settings_.launcher.empty() ? std::nullopt : resolved(settings_.launcher);
        std::erase_if(granted.readable, [&](fs::path const& p) {
            if (launcher && p == *launcher) return false;
            return !root || !is_within(p, *root);
        });
        // the entries it reads, which hold the cache root's entry by inheritance unless they were unpacked while it was
        // written (by an earlier otok, or beside another otok process making the first grant), docs/PLAN.md decision 172
        for (fs::path const& e : cache_entries) {
            if (auto r = resolved(e); r && root && is_within(*r, *root)) granted.readable.push_back(*r);
        }
        if (auto ok = grant_sandbox_access(settings_.sandbox, granted); !ok) return std::unexpected{ok.error()};
    }
    return sandbox_command(settings_.sandbox, spec, file);
}

result<void> builder::grant_cache_to_sandbox() const
{
    if (settings_.isolation != build_isolation::sandbox || settings_.sandbox.kind != host_sandbox::mechanism::appcontainer) return {};
    std::error_code ec;
    fs::create_directories(long_path(cache_.root()), ec);
    auto const root = resolved_path(cache_.root());
    if (!root) return {};
    sandbox_spec spec;
    spec.readable.push_back(*root);
    return grant_sandbox_access(settings_.sandbox, spec);
}

result<void> builder::check_sandbox_reads(std::vector<std::pair<fs::path, std::string>> const& needed)
{
    if (settings_.isolation != build_isolation::sandbox || settings_.sandbox.kind != host_sandbox::mechanism::appcontainer) return {};
    // what lies in the cache and otok itself are granted by otok (sandbox_command_of); the rest is the user's
    auto const root = resolved_path(cache_.root());
    std::vector<fs::path> paths;
    std::map<fs::path, std::string> who;
    std::vector<std::pair<fs::path, std::string>> refused;
    {
        std::lock_guard lock{mutex_};
        for (auto const& [p, what] : needed) {
            auto const r = resolved_path(p);
            if (!r || (root && is_within(*r, *root)) || who.contains(*r)) continue;
            if (auto const known = sandbox_reads_.find(*r); known != sandbox_reads_.end()) {
                if (!known->second) refused.emplace_back(*r, what);
                continue;
            }
            paths.push_back(*r);
            who.emplace(*r, what);
        }
    }
    auto unreadable = sandbox_unreadable(settings_.sandbox, paths);
    if (!unreadable) return std::unexpected{unreadable.error()};
    {
        std::lock_guard lock{mutex_};
        for (fs::path const& p : paths) {
            bool const readable = std::ranges::find(*unreadable, p) == unreadable->end();
            sandbox_reads_.insert_or_assign(p, readable);
            if (!readable) refused.emplace_back(p, who.at(p));
        }
    }
    if (refused.empty()) return {};
    std::ranges::sort(refused);
    std::string text = "the sandbox cannot read what the builds need; otok does not change the access of files outside its cache "
                       "(docs/PLAN.md decision 109):";
    for (auto const& [p, what] : refused) text += "\n  '" + path_to_utf8(fs::path{p}.make_preferred()) + "', for " + what;
    text += "\nlet it read them, once (as their owner or an administrator):";
    for (auto const& [p, what] : refused) text += "\n  " + sandbox_read_command(settings_.sandbox, p);
    text += "\nor build without the sandbox: --no-sandbox, OTOK_SANDBOX=0 or 'sandbox = false' in config.toml";
    return fail(text);
}

void builder::check_sandbox_exits()
{
    // the load of a sandboxed build cannot tell it from the kernel's own work (ACLs written, many processes ending at
    // once took most of a core on a healthy machine): empty processes before it can
    constexpr int processes = 50;
    constexpr double much = 0.005;  // seconds per process; healthy well under 0.001, the bad state ~0.02
    auto const started = std::chrono::steady_clock::now();
    std::uint64_t const task = settings_.display ? settings_.display->begin("checking the sandbox") : 0;
    auto const cost = sandbox_exit_cost(settings_.sandbox, processes);
    if (settings_.display) settings_.display->end(task);
    if (!cost) {
        say("warning: cannot check the sandbox: " + cost.error().message);
        return;
    }
    std::chrono::duration<double> const took = std::chrono::steady_clock::now() - started;
    char text[160];
    std::snprintf(text, sizeof text, "checked the sandbox: %.2f ms of the kernel for each of its processes that ends (%.1f s)", *cost * 1000,
        took.count());
    say(text);
    if (*cost > much) {
        say("warning: Windows spends much time in the kernel after each process of the sandbox ends: builds will be slow and the "
            "desktop may stall; a reboot usually clears it, and --no-sandbox builds without the sandbox");
    }
}

jobserver_protocol builder::jobserver_client(std::string const& tool, env_vars const& env)
{
    auto program = find_program(tool, env, cache_.tmp());
    if (!program) return jobserver_protocol::none;
    std::string const key = path_to_utf8(*program);
    {
        std::lock_guard lock{mutex_};
        if (auto it = jobserver_clients_.find(key); it != jobserver_clients_.end()) return it->second;
    }
    jobserver_protocol const protocol = jobserver_protocol_of(tool, env);
    std::lock_guard lock{mutex_};
    jobserver_clients_.insert_or_assign(key, protocol);
    return protocol;
}

locked_package const* builder::locked_of(resolved_package const& p, bool tool) const
{
    if (tool) return lock_.find_tool(p.id, r_.tool_graphs[p.graph].environment.text());
    return lock_.find(p.library, p.target, r_.graphs[p.graph].environment.text());
}

resolved_package const* builder::tool_dependency_of(resolved_package const& p, std::string_view library) const
{
    for (std::string const& id : p.dependencies) {
        if (split_tool_reference(id).first == library) return r_.find_tool(id);
    }
    return nullptr;
}

result<std::string> builder::recipe_hash(resolved_package const& p, bool tool)
{
    std::string const key = package_key(p.id, tool);
    // the recipe of otok.dev.toml: its working tree, which the dev slice keeps apart (otok-dev-toml.md 4)
    if (auto const in = inputs_.find(key); in != inputs_.end() && in->second.dev && in->second.dev->recipe) return std::string{"dev"};
    if (!p.chosen.recipe_sha256.empty()) return p.chosen.recipe_sha256;
    if (auto it = recipe_hashes_.find(key); it != recipe_hashes_.end()) return it->second;
    auto const in = inputs_.find(key);
    if (in == inputs_.end()) return fail("its inputs were not fetched");
    auto hash = tree_hash(in->second.recipe_dir);  // a local recipe: its contents at build time
    if (!hash) return fail("cannot hash the recipe: " + hash.error().message);
    recipe_hashes_.emplace(key, *hash);
    return *hash;
}

result<void> builder::apply_patches(recipe const& rec, fs::path const& recipe_dir, fs::path const& source, fs::path const& work,
    fs::path const& log) const
{
    for (std::string const& patch : rec.source.patches) {
        if (!settings_.git) return fail("applying patches needs git, and git is not in PATH");
        git_tool git = *settings_.git;
        // git must not take a repository around the copy for the one to patch
        git.env["GIT_CEILING_DIRECTORIES"] = path_to_utf8(virtual_drives::to_real(work));
        // in the real directory: git is otok's, not the build's, and has no otok-sandbox.dll to give it the paths through a
        // virtual drive, so the working directory it is given and the one it resolves would differ (core/virtual_drives)
        auto applied = run_git(git, {"apply", "-p1", "--whitespace=nowarn", path_to_utf8(recipe_dir / path_from_utf8(patch))},
            virtual_drives::to_real(source), log);
        if (!applied) return fail("the patch '" + patch + "' does not apply: " + applied.error().message);
    }
    return {};
}

result<void> builder::prepare_sources(resolved_package const& p, built_package& out)
{
    recipe const& rec = *p.chosen.recipe;
    std::string const label = p.library + " " + rec.version->str();
    locked_package const* locked = locked_of(p, false);
    if (!locked) return fail(label + " is not in otok.lock");
    auto const in = inputs_.find(package_key(p.id, false));
    if (in == inputs_.end()) return fail(label + ": its inputs were not fetched");
    package_inputs const& inputs = in->second;

    // The key (cache-key.md 3.1): what the patched tree depends on.
    std::map<std::string, std::string> key;
    key["key-format"] = key_format;
    key["entry"] = "sources";
    key["library"] = p.library;
    key["version"] = rec.version->str();
    key["revision"] = std::to_string(rec.revision);
    key["recipe-sha256"] = out.recipe_sha256;
    key["source"] = source_pin(locked->source);
    if (locked->source.type == locked_location::kind::local) {
        auto hash = tree_hash(inputs.source, tree_links::record);
        if (!hash) return fail(label + ": cannot hash the source in '" + slashed(inputs.source) + "': " + hash.error().message);
        key["source"] = "local:" + *hash;
    }
    std::string const text = key_text(key);
    out.sources_key = sha256_hex(text);
    fs::path const entry = cache_.root() / "builds" / p.library / (rec.version->str() + "-r" + std::to_string(rec.revision)) / "sources"
        / out.sources_key.substr(0, 32);
    out.sources = entry / "source";

    std::error_code ec;
    if (fs::exists(entry, ec)) {
        cache_.mark_used(entry);
        say(label + " source: cached");
        return {};
    }
    say("patching the source of " + label);
    fs::path const work = work_root_ / (p.library + "-sources");
    auto made = cache_.ensure(entry, "patching the source of " + label, [&](fs::path const& staging) -> result<void> {
        fs::remove_all(long_path(work), ec);
        fs::create_directories(work, ec);
        fs::path const log = work / "patch.log";
        std::ofstream{log, std::ios::binary};
        auto failed = [&](std::string const& message) -> result<void> {
            std::string const tail = log_tail(log, 30);
            std::string const kept = keep_failure(cache_, work, log, text, p.library + "-sources", true, settings_.keep_build_dirs);
            return fail(label + ": " + message + (tail.empty() ? "" : "\nthe end of the log:\n" + tail) + kept);
        };
        if (auto ok = copy_tree(inputs.source, work / "source"); !ok) return failed("cannot copy the source: " + ok.error().message);
        if (auto ok = apply_patches(rec, inputs.recipe_dir, work / "source", work, log); !ok) return failed(ok.error().message);
        fs::create_directories(long_path(staging), ec);
        rename_path(work / "source", staging / "source", ec);
        if (ec) return failed("cannot move the patched source into the cache: " + ec.message());
        std::ofstream{long_path(staging / "key.txt"), std::ios::binary} << text;
        fs::remove_all(long_path(work), ec);
        return {};
    });
    if (!made) return std::unexpected{made.error()};
    return {};
}

namespace {

// The libraries of a slice entry that comes from a store, as the builder checks those it builds (cache.md 12.2): their kinds
// by the linkage, and what the target checks of them (their architectures).
result<void> check_stored_libraries(build_output const& out, slice_spec const& spec, build_target& target)
{
    if (spec.headers && !out.libraries.empty()) return fail("the headers slice has libraries");
    for (auto const& [name, lib] : out.libraries) {
        std::string const what = "the library '" + name + "' (" + slashed(lib) + ")";
        binary_kind const kind = binary_kind_of(lib);
        auto const runtime = out.runtimes.find(name);
        if (spec.linkage == "static") {
            if (kind != binary_kind::archive || runtime != out.runtimes.end()) return fail(what + " is not a static archive");
        } else if (runtime != out.runtimes.end()) {
            if (kind != binary_kind::archive || binary_kind_of(runtime->second) != binary_kind::pe_dll) return fail(what + " is not a DLL with its import library");
        } else if (kind != binary_kind::archive && kind != binary_kind::elf_shared && kind != binary_kind::macho_dylib) {
            return fail(what + " is neither a static archive nor a dynamic library");
        }
        if (auto ok = target.check_library(lib, spec); !ok) return fail(what + ": " + ok.error().message);
    }
    return {};
}

}

result<void> builder::ensure_inputs(std::string const& package)
{
    if (!settings_.fetch) return {};
    std::lock_guard lock{fetch_mutex_};
    if (fetched_.contains(package)) return {};
    if (auto ok = settings_.fetch({package}, inputs_); !ok) return ok;
    fetched_.insert(package);
    return {};
}

result<void> builder::ensure_built(std::string const& id)
{
    auto const it = task_of_.find(id);
    if (it == task_of_.end() || it->second >= task_runs_.size()) return fail("the slice '" + id + "' is not part of this build");
    return task_runs_[it->second]();
}

std::optional<std::string> builder::fetch_from_store(std::string const& key, fs::path const& entry, slice_spec const& spec, build_target& target,
    std::string const& label)
{
    for (build_cache_use const& s : settings_.stores) {
        std::string const& url = s.store.url();
        auto found = s.store.lookup(key);
        if (!found) {
            say("warning: " + label + ": " + found.error().message);
            continue;
        }
        if (!*found) continue;
        entry_descriptor const d = **found;
        auto made = cache_.ensure(entry, "taking " + label + " from '" + url + "'", [&](fs::path const& staging) -> result<void> {
            // under the entry's lock: one process at a time for this key
            fs::path const archive = cache_.tmp() / (key.substr(0, 32) + ".tar.zst");
            auto ok = s.store.download(d, archive);
            if (ok) ok = unpack_entry_archive(archive, staging, key);
            std::error_code ec;
            fs::remove(long_path(archive), ec);
            if (!ok) return ok;
            auto out = read_result(staging);
            if (ok && !out) ok = fail(out.error().message);
            if (ok) ok = check_stored_libraries(*out, spec, target);
            if (!ok) fs::remove_all(long_path(staging), ec);
            return ok;
        });
        if (made) return url;
        say("warning: " + label + " from '" + url + "': " + made.error().message + "; not taken");
    }
    return std::nullopt;
}

void builder::push_to_stores(std::string const& key, fs::path const& entry, bool local, std::string const& label, bool reproducible)
{
    std::vector<build_cache_use const*> to;
    for (build_cache_use const& s : settings_.stores) {
        if (s.push && (!local || s.push_local)) to.push_back(&s);
    }
    if (to.empty()) return;
    std::lock_guard lock{push_mutex_};
    pushes_.emplace_back([this, key, entry, label, to = std::move(to), reproducible]() mutable {
        // each store's ac/<key> read first: a slice another machine pushed meanwhile, or one of the local cache, is there most
        // often, and the archive is costly to make; what a store has is kept as it is (cache.md 12.3)
        std::erase_if(to, [&](build_cache_use const* s) {
            auto found = s->store.lookup(key);
            if (!found) say("warning: cannot push " + label + ": " + found.error().message);
            return !found || found->has_value();
        });
        if (to.empty()) return;
        fs::path const archive = cache_.tmp() / ("push-" + key.substr(0, 32) + ".tar.zst");
        auto written = write_entry_archive(entry, archive);
        std::error_code ec;
        if (!written) {
            fs::remove(long_path(archive), ec);
            say("warning: cannot push " + label + ": " + written.error().message);
            return;
        }
        entry_descriptor const d = describe_push(*written, settings_.pushed_by);
        for (build_cache_use const* s : to) {
            auto pushed = s->store.push(key, archive, d);
            if (!pushed) {
                say("warning: cannot push " + label + ": " + pushed.error().message);
            } else if (pushed->other && reproducible) {
                say("warning: " + label + " is in '" + s->store.url() + "' already with other contents (pushed by '" + pushed->other->pushed_by
                    + "' from '" + pushed->other->machine + "'): its build is not reproducible; the first push stays");
            } else if (pushed->added) {
                say("pushed " + label + " to '" + s->store.url() + "'");
            }
        }
        fs::remove(long_path(archive), ec);
    });
}

void builder::join_pushes()
{
    std::vector<std::thread> pushes;
    {
        std::lock_guard lock{push_mutex_};
        pushes.swap(pushes_);
    }
    for (std::thread& t : pushes) t.join();
}

result<builder::slice_plan> builder::plan_slice(resolved_package const& p, bool tool, slice_spec const& spec, build_entry entry,
    std::optional<dependency_key> const& tools, key_lookup const& find)
{
    std::size_t const c = settings_.configuration;
    recipe const& rec = *p.chosen.recipe;
    bool const building_tools = entry == build_entry::build_tools;
    std::string const label = (tool ? "tool " : "") + p.library + " " + rec.version->str() + (building_tools ? " (build_tools)" : "");
    locked_package const* locked = locked_of(p, tool);
    if (!locked) return fail(label + " is not in otok.lock");
    std::string const package = package_key(p.id, tool);
    auto const in = inputs_.find(package);
    if (in == inputs_.end()) return fail(label + ": its inputs were not fetched");
    package_inputs const& inputs = in->second;

    slice_plan plan;
    plan.target = target_of_slice(targets_, spec);
    if (!plan.target) return fail(label + ": no target builds platform '" + spec.platform + "'");
    plan.os = plan.target->info().name;
    std::string const& os = plan.os;
    {
        // a target may discover its tools on first use
        std::lock_guard lock{mutex_};
        auto profile = plan.target->profile(spec);
        if (!profile) return fail(label + " for " + slice_label(spec) + ": " + profile.error().message);
        plan.profile = std::move(*profile);
        if (described_.emplace(os, plan.profile.description).second
            && (!settings_.announced || settings_.announced->first(os + ": " + plan.profile.description))) {
            progress_ << "toolchain of '" << os << "': " << plan.profile.description << "\n" << std::flush;
        }
    }
    merged_options const& options = p.configurations[c].options;

    // The key (cache-key.md 2, 3); of the headers slice, without what tells the slices of a target apart (cache-key.md 3.2).
    bool const headers = spec.headers;
    // what conditions see of the slice (recipe-toml.md 9.1): in the headers slice no platform, whose tests fail, and no
    // architecture or environment, whose tests hold
    std::string const platform = headers ? std::string{} : spec.platform;
    std::string const arch = headers ? std::string{} : spec.arch;
    build_environment const* const environment = headers ? nullptr : environment_of(spec);
    std::map<std::string, std::string> key;
    key["key-format"] = key_format;
    key["toolchain-profile"] = toolchain_profile_version;
    key["os"] = os;
    key["slice"] = slice_name(spec);
    if (!headers) {
        if (!spec.environment.compiler.empty()) key["environment"] = spec.environment.text();
        if (host_libc() == "musl") key["host-libc"] = "musl";  // absent elsewhere: the keys of other machines unchanged (decision 105)
        key["linkage"] = spec.linkage;
        key["configuration"] = spec.both ? std::string{"debug,release"} : spec.configuration;  // cache-key.md 3.3
        if (!spec.deployment.empty()) key["deployment"] = spec.deployment;
    }
    key["library"] = p.library;
    key["version"] = rec.version->str();
    key["revision"] = std::to_string(rec.revision);
    auto recipe_sha256 = recipe_hash(p, tool);
    if (!recipe_sha256) return fail(label + ": " + recipe_sha256.error().message);
    key["recipe-sha256"] = *recipe_sha256;
    // a recipe of a path of this machine (cache.md 12.3)
    plan.local = locked->kind == locked_package::recipe_kind::path;
    // a recipe otok publish publishes is built here, never taken from a store (cache.md 12.2): the one of its project, a git
    // recipe, and those it publishes with it, of the index
    plan.from_stores = !settings_.built_here.contains(*recipe_sha256);
    key["source"] = source_pin(locked->source);
    // the working trees of otok.dev.toml: `dev`, their contents are the dev slice's business (otok-dev-toml.md 4)
    plan.dev = inputs.dev.has_value();
    bool const dev_source = plan.dev && inputs.dev->source;
    if (dev_source) key["source"] = "dev";
    if (locked->source.type == locked_location::kind::local || locked->source.type == locked_location::kind::path) plan.local = true;
    if (!dev_source && locked->source.type == locked_location::kind::local) {
        std::string hash;
        {
            std::lock_guard lock{mutex_};
            if (auto it = source_hashes_.find(package); it != source_hashes_.end()) hash = it->second;
        }
        if (hash.empty()) {
            auto made = tree_hash(inputs.source, tree_links::record);
            if (!made) return fail(label + ": cannot hash the source in '" + slashed(inputs.source) + "': " + made.error().message);
            hash = *made;
            std::lock_guard lock{mutex_};
            source_hashes_.emplace(package, hash);
        }
        key["source"] = "local:" + hash;
    }
    for (locked_resource const& res : locked->resources) {
        auto const declared = std::ranges::find(rec.resources, res.name, &recipe_resource::name);
        if (declared != rec.resources.end() && declared->when && !condition_holds(*declared->when, options, "", "", arch, environment)) continue;
        key["resource." + res.name] = plan.dev && inputs.dev->resources.contains(res.name) ? "dev" : source_pin(res.location);
    }
    // file options (recipe-toml.md 8.3): their contents in the key, not their paths; a copy for the build
    for (auto const& [name, value] : options) {
        option_schema const* o = rec.find_option(name);
        if (!o || o->type != option_type::file) {
            plan.option_keys[name] = format_option_value(value);
            continue;
        }
        std::string const& path = std::get<std::string>(value);
        if (path.empty()) {
            plan.option_keys[name] = "none";
            continue;
        }
        fs::path const file = project_dir_ / path_from_utf8(path);
        auto hash = sha256_file(file);
        if (!hash) return fail(label + ": the file '" + path + "' of option '" + name + "': " + hash.error().message);
        plan.option_keys[name] = "sha256:" + *hash;
        plan.option_files.emplace(name, file);
    }
    for (auto const& [name, value] : plan.option_keys) key["option." + name] = value;
    if (!headers) {
        for (auto const& [name, value] : plan.profile.identity) key["toolchain." + name] = value;
    }
    // the recipe's toolchains as check_toolchains found them (recipe-toml.md 13), those this slice needs: one the check found
    // for the package may be for some architectures or environments only (recipe-toml.md 9.1)
    if (!rec.toolchains.empty()) {
        auto const it = settings_.toolchains.find(toolchain_choice_key(os, package));
        if (it == settings_.toolchains.end()) return fail(label + ": its toolchains were not checked for the target '" + os + "'");
        plan.toolchains = &it->second;
        for (auto const& [name, found] : it->second) {
            auto const req = std::ranges::find(rec.toolchains, name, &toolchain_requirement::name);
            bool const needed = req == rec.toolchains.end() || !req->when || condition_holds(*req->when, options, os, "", arch, environment);
            if (needed) key["toolchains." + name] = found.version;
        }
    }
    // the pkg-config modules of the build machine the recipe takes (recipe-toml.md 3.3): their versions in the key
    if (!rec.system_modules.empty() && !headers) {
        std::vector<std::string> active;
        for (product_link const& m : rec.system_modules) {
            if (!m.when || condition_holds(*m.when, options, os, "")) active.push_back(m.library);
        }
        if (!active.empty()) {
            if (!settings_.system) return fail(label + ": the pkg-config modules of its [system] cannot be asked of this machine (recipe-toml.md 3.3)");
            auto asked = settings_.system->ask(active);
            if (!asked) return fail(label + ": " + system_lack_message(asked.error(), rec, settings_.os_release));
            for (system_module const& m : asked->modules) key["system." + m.name] = m.version;
            plan.system = std::move(*asked);
        }
    }
    plan.project = building_tools || headers ? compile_flags{} : project_flags(p.library, tool, os);
    for (auto const& [name, flags] : {std::pair{"cflags", &plan.project.cflags}, std::pair{"cxxflags", &plan.project.cxxflags},
             std::pair{"ldflags", &plan.project.ldflags}}) {
        if (!flags->empty()) key[std::string{"flags."} + name] = flags_text(*flags);
    }
    // the standards of the target, as the resolution chose them (otok-toml.md 5.1); a tool dependency's own; build_tools get
    // none, as they get no project flags
    if (tool && !building_tools) {
        // its own in [tool-deps], else the one of the tools it is linked with (docs/PLAN.md decision 116)
        auto const chosen = r_.tool_standards.find(p.id);
        for (language const l : languages) {
            plan.standards[l] = standard_of(m_, nullptr, p.library, true, plan.target->info(), l);
            if (!plan.standards[l] && chosen != r_.tool_standards.end()) plan.standards[l] = chosen->second[l];
        }
    } else if (!building_tools && !headers && settings_.configuration < r_.standards.size()) {
        auto const& chosen = r_.standards[settings_.configuration];
        if (auto it = chosen.find(os); it != chosen.end()) plan.standards = it->second;
    }
    for (language const l : languages) {
        if (plan.standards[l]) key[std::string{standard_key(l)}] = std::to_string(*plan.standards[l]);
    }

    // the defines of the dependencies' products, which their headers may need (build-lua-api.md 4)
    auto const add_defines = [](std::vector<std::string>& to, std::vector<std::string> const& from) {
        for (std::string const& d : from) {
            if (std::ranges::find(to, d) == to.end()) to.push_back(d);
        }
    };
    auto const take = [&](dependency_key const& d) {
        plan.known = plan.known && d.known;
        plan.local = plan.local || d.local;
        return d.known ? d.key : std::string{"unknown"};
    };
    for (recipe_dependency const& d : rec.dependencies) {
        if (building_tools) break;  // the tool slice has only the tool dependencies
        if (d.when && !condition_holds(*d.when, options, os, platform)) continue;
        // a tool package names its dependencies by id (otok-lock.md 5.7)
        resolved_package const* dp = tool ? tool_dependency_of(p, d.library) : r_.find(d.library, p.target);
        // the headers slice has those built from a headers slice too (build-lua-api.md 3.5)
        if (headers && (!dp || !headers_packages_.contains(package_key(dp->id, false)))) continue;
        if (spec.both && !tool) {
            // the slices of both configurations of the dependency, one key when it is built in one slice of both too (cache-key.md 3.3)
            std::map<std::string, dependency_key> of;
            for (char const* configuration : {"debug", "release"}) {
                slice_spec one = spec;
                one.both = false;
                one.configuration = configuration;
                auto const dep = dp ? find(slice_id(dp->id, false, one)) : std::nullopt;
                if (!dep) return fail(label + ": its dependency '" + d.library + "' was not built for " + slice_label(one));
                of.emplace(configuration, *dep);
            }
            dependency_key const& r = of.at("release");
            dependency_key const& g = of.at("debug");
            if (r.known && g.known && r.key == g.key) {
                key["dep." + d.library] = take(r);
            } else {
                key["dep." + d.library + ".debug"] = take(g);
                key["dep." + d.library + ".release"] = take(r);
            }
            add_defines(plan.inherited, r.defines);
            continue;
        }
        auto const dep = dp ? find(slice_id(dp->id, tool, tool ? *tool_slice_ : spec)) : std::nullopt;
        if (!dep) return fail(label + ": its dependency '" + d.library + "' was not built for " + slice_label(spec));
        key["dep." + d.library] = take(*dep);
        add_defines(plan.inherited, dep->defines);
    }
    for (std::size_t i = 0; i < rec.tool_dependencies.size(); ++i) {
        recipe_dependency const& d = rec.tool_dependencies[i];
        if (d.when && !condition_holds(*d.when, options, os, platform, arch, environment)) continue;
        if (i >= p.tool_edges.size() || p.tool_edges[i].empty()) continue;  // inactive in every configuration resolved
        resolved_package const* dp = r_.find_tool(p.tool_edges[i]);
        auto const dep = dp ? find(slice_id(dp->id, true, *tool_slice_)) : std::nullopt;
        if (!dep) return fail(label + ": its tool dependency '" + p.tool_edges[i] + "' was not built");
        key["tool." + dp->library] = take(*dep);
    }
    if (tools) key["build-tools"] = take(*tools);
    if (!plan.inherited.empty()) key["defines"] = flags_text(plan.inherited);
    // the libraries a dynamic slice's recipe exports, which its hiding flags leave out (otok-toml.md 5.2, docs/PLAN.md decision
    // 178); absent when none, so that other slices keep their keys
    if (!tool && !headers && !building_tools && spec.linkage == "dynamic") {
        std::string exports;
        for (std::string const& library : detail::exported_libraries(p, c, os, platform)) exports += (exports.empty() ? "" : ",") + library;
        if (!exports.empty()) key["exports"] = exports;
    }
    key["entry"] = building_tools ? "build_tools" : "build";
    // build.lua sees it (slice.is_tool): a library that is a tool too builds its programs there only (recipe-toml.md 13.2)
    if (tool) key["tool"] = "true";
    plan.text = key_text(key);
    plan.hex = sha256_hex(plan.text);
    // its own products' defines, as packaging chooses them (recipe-toml.md 11), then its dependencies'
    for (product const& prod : rec.products) {
        if (prod.when && !condition_holds(*prod.when, options, os, "")) continue;
        for (product_define const& d : prod.defines) {
            if (!d.when || condition_holds(*d.when, options, os, "", {}, nullptr, headers ? std::string{} : spec.linkage)) add_defines(plan.defines, {d.define});
        }
    }
    add_defines(plan.defines, plan.inherited);
    plan.entry = cache_.root() / "builds" / p.library / (rec.version->str() + "-r" + std::to_string(rec.revision)) / "slices" / plan.hex.substr(0, 32);
    plan.work_name = p.library + "-" + slice_name(spec) + (spec.both ? "-both" : spec.configuration == "debug" ? "-debug" : "") + (tool ? "-tool" : "") + (building_tools ? "-tools" : "");
    // a dev slice: built every time in its work directory, kept in dev/, which is its entry (otok-dev-toml.md 4)
    if (plan.dev) plan.entry = cache_.root() / "dev" / cache_store::project_key(project_dir_) / plan.work_name;
    return plan;
}

result<built_slice> builder::build_slice(resolved_package const& p, bool tool, slice_spec const& spec, build_entry entry,
    built_slice const* tools)
{
    std::size_t const c = settings_.configuration;
    recipe const& rec = *p.chosen.recipe;
    bool const building_tools = entry == build_entry::build_tools;
    std::string const label = (tool ? "tool " : "") + p.library + " " + rec.version->str() + (building_tools ? " (build_tools)" : "");
    auto const in = inputs_.find(package_key(p.id, tool));
    if (in == inputs_.end()) return fail(label + ": its inputs were not fetched");
    package_inputs const& inputs = in->second;

    // a slice this one needs: built before it started (the executor's order), or now, when the plan thought it not needed
    // (cache.md 12.2: the slices of a package found in a cache need nothing of theirs); `dep_failure` the error of building it
    std::optional<error> dep_failure;
    auto const find_built = [&](resolved_package const* dp, bool tool_dep, slice_spec const* of = nullptr) -> built_slice const* {
        if (!dp) return nullptr;
        // a slice of both configurations looks for the release slice unless told otherwise (build-lua-api.md 3.6)
        slice_spec release = spec;
        release.both = false;
        std::string const id = slice_id(dp->id, tool_dep, tool_dep ? *tool_slice_ : of ? *of : release);
        {
            std::lock_guard lock{mutex_};
            if (auto const it = built_.find(id); it != built_.end()) return &it->second;
        }
        if (auto ok = ensure_built(id); !ok) {
            dep_failure = ok.error();
            return nullptr;
        }
        std::lock_guard lock{mutex_};
        auto const it = built_.find(id);
        return it == built_.end() ? nullptr : &it->second;
    };
    // the key with those of the slices it needs as they were built (a dev slice's from its output), or as planned
    // (cache-key.md 3)
    auto planned = plan_slice(p, tool, spec, entry, tools ? std::optional{dependency_key{tools->key, tools->defines}} : std::nullopt,
        [&](std::string const& id) -> std::optional<dependency_key> {
            std::lock_guard lock{mutex_};
            if (auto const it = built_.find(id); it != built_.end()) return dependency_key{it->second.key, it->second.defines};
            if (auto const it = planned_.find(id); it != planned_.end() && it->second.known) return it->second;
            return std::nullopt;
        });
    if (!planned) return std::unexpected{planned.error()};
    slice_plan& plan = *planned;
    build_target* const target = plan.target;
    std::string const& os = plan.os;
    toolchain_profile const* const profile = &plan.profile;
    merged_options const& options = p.configurations[c].options;
    bool const headers = spec.headers;
    std::string const platform = headers ? std::string{} : spec.platform;
    std::string const arch = headers ? std::string{} : spec.arch;
    build_environment const* const environment = headers ? nullptr : environment_of(spec);
    std::map<std::string, std::string> const& option_keys = plan.option_keys;
    std::map<std::string, fs::path> const& option_files = plan.option_files;
    language_standards const& standards = plan.standards;
    compile_flags const& project = plan.project;
    chosen_toolchains const* const toolchains = plan.toolchains;
    std::vector<std::string> const& inherited = plan.inherited;
    std::string const& text = plan.text;
    std::string const& hex = plan.hex;
    bool const dev = plan.dev;
    // one work directory per key: a name another slice of this builder holds (tool packages of one library in two versions)
    // takes the start of the key's hash (cache.md 7.1)
    if (!plan.dev) {
        std::lock_guard lock{mutex_};
        if (auto const [it, added] = work_names_.try_emplace(plan.work_name, plan.hex); !added && it->second != plan.hex) {
            plan.work_name += "-" + plan.hex.substr(0, 8);
        }
    }
    std::string const& work_name = plan.work_name;
    // whether this slice needs a toolchain: one the check found for the package may be for some architectures or
    // environments only (recipe-toml.md 9.1)
    auto const slice_needs = [&](std::string const& name) {
        auto const req = std::ranges::find(rec.toolchains, name, &toolchain_requirement::name);
        return req == rec.toolchains.end() || !req->when
            || condition_holds(*req->when, options, os, "", arch, environment);
    };

    built_slice out;
    out.spec = spec;
    out.key = hex;
    out.option_keys = option_keys;
    out.defines = plan.defines;
    out.entry = plan.entry;
    // for --format json (cli-json.md 9)
    auto const report_slice = [&](slice_event::kind state, double seconds, std::string message = {}, fs::path log = {}, std::string hint = {},
                                  std::string from = {}) {
        if (!settings_.on_slice) return;
        settings_.on_slice({state, p.library, p.id, rec.version->str(), rec.revision, tool, building_tools, spec, seconds,
            dev ? inputs.dev->label : std::string{}, std::move(from), std::move(message), std::move(log), std::move(hint)});
    };
    // a failure once the slice has started building, with what `failed` below kept of it
    fs::path failed_log;
    std::string failed_hint;
    std::optional<std::chrono::steady_clock::time_point> building_since;
    auto const failure = [&](std::unexpected<error> e) {
        std::chrono::duration<double> const took = building_since ? std::chrono::steady_clock::now() - *building_since : std::chrono::duration<double>{};
        report_slice(slice_event::kind::failed, took.count(), e.error().message, failed_log, failed_hint);
        return e;
    };
    std::error_code ec;
    if (!dev && fs::exists(out.entry, ec)) {
        auto result = read_result(out.entry);
        if (result) {
            out.output = std::move(*result);
            out.cached = true;
            cache_.mark_used(out.entry);
            report_slice(slice_event::kind::cached, 0);
            say(label + " " + slice_label(spec) + ": cached" + slice_done(p.id, tool, entry));
            // a slice of a recipe otok publish publishes, built here before (its dry run, or a bump's): to the stores that
            // lack it, as if built now (cache.md 12.3); an entry of an otok before the build cache has no licenses/ to push
            if (!plan.from_stores && plan.known && !settings_.stores.empty() && fs::is_directory(long_path(out.entry / "licenses"), ec)) {
                push_to_stores(hex, out.entry, plan.local, label + " for " + slice_label(spec), plan.profile.reproducible);
            }
            return out;
        }
        // damaged (by an older otok, or by hand): removed and built again (cache.md 6.2)
        say("warning: " + result.error().message + "; building it again");
        auto gone = cache_.discard(out.entry, "removing the damaged " + label + " for " + slice_label(spec),
            [](fs::path const& entry) { return !read_result(entry); });
        if (!gone) return std::unexpected{gone.error()};
    }
    // from a store of the shared build cache, which the plan found holding it (cache.md 12.2)
    if (!dev && plan.known && plan.from_stores && !settings_.stores.empty()) {
        if (auto const from = fetch_from_store(hex, out.entry, spec, *target, label + " for " + slice_label(spec))) {
            if (auto result = read_result(out.entry)) {
                out.output = std::move(*result);
                out.cached = true;
                report_slice(slice_event::kind::cached, 0, {}, {}, {}, *from);
                say(label + " " + slice_label(spec) + ": from " + *from + slice_done(p.id, tool, entry));
                return out;
            }
        }
    }
    // built here: with its inputs (cache.md 12.2)
    if (auto ok = ensure_inputs(package_key(p.id, tool)); !ok) return fail(label + ": " + ok.error().message);

    slice_context slice;
    // the entries of the cache it reads, each checked readable to the AppContainer (docs/PLAN.md decision 172)
    std::vector<fs::path> used_entries;
    if (tools) used_entries.push_back(tools->entry);
    for (recipe_dependency const& d : rec.dependencies) {
        if (building_tools) break;  // the tool slice has only the tool dependencies
        if (d.when && !condition_holds(*d.when, options, os, platform)) continue;
        resolved_package const* dp = tool ? tool_dependency_of(p, d.library) : r_.find(d.library, p.target);
        if (headers && (!dp || !headers_packages_.contains(package_key(dp->id, false)))) continue;
        if (spec.both && !tool) {
            // the release slice of the dependency, and each configuration's (build-lua-api.md 3.6)
            slice_dependency both_of;
            for (char const* configuration : {"release", "debug"}) {
                slice_spec one = spec;
                one.both = false;
                one.configuration = configuration;
                built_slice const* dep = find_built(dp, false, &one);
                if (dep_failure) return std::unexpected{*dep_failure};
                if (!dep || !dp) return fail(label + ": its dependency '" + d.library + "' was not built for " + slice_label(one));
                used_entries.push_back(dep->entry);
                slice_dependency of = dependency_of(*dep, *dp, c);
                if (std::string_view{configuration} == "release") both_of = of;
                both_of.configurations.emplace(configuration, std::make_shared<slice_dependency const>(std::move(of)));
            }
            slice.deps.emplace(d.library, std::move(both_of));
            continue;
        }
        built_slice const* dep = find_built(dp, tool);
        if (dep_failure) return std::unexpected{*dep_failure};
        if (!dep || !dp) return fail(label + ": its dependency '" + d.library + "' was not built for " + slice_label(spec));
        used_entries.push_back(dep->entry);
        slice.deps.emplace(d.library, dependency_of(*dep, *dp, c));
    }
    // the programs of toolchains their recipes built (recipe-toml.md 13.1, 13.2): name → program; scripts among them → their interpreter
    std::map<std::string, fs::path> built_toolchains;
    std::map<fs::path, fs::path> interpreted;
    for (std::size_t i = 0; i < rec.tool_dependencies.size(); ++i) {
        recipe_dependency const& d = rec.tool_dependencies[i];
        if (d.when && !condition_holds(*d.when, options, os, platform, arch, environment)) continue;
        if (i >= p.tool_edges.size() || p.tool_edges[i].empty()) continue;  // inactive in every configuration resolved
        resolved_package const* dp = r_.find_tool(p.tool_edges[i]);
        built_slice const* dep = find_built(dp, true);
        if (dep_failure) return std::unexpected{*dep_failure};
        if (!dep || !dp) return fail(label + ": its tool dependency '" + p.tool_edges[i] + "' was not built");
        used_entries.push_back(dep->entry);
        if (d.programs.empty()) {
            slice.tool_deps.emplace(dp->library, dependency_of(*dep, *dp, c));
            continue;
        }
        for (std::string const& name : d.programs) {
            auto const program = dep->output.programs.find(name);
            if (program == dep->output.programs.end()) {
                return fail(label + ": the toolchain '" + name + "' comes from the tool recipe " + dp->library + " " + dp->chosen.recipe->version->str()
                    + ", which builds no program '" + name + "' ([tool] programs, recipe-toml.md 13.1)");
            }
            built_toolchains.emplace(name, program->second);
            // a script: run by the interpreter the tool recipe built it for, a toolchain of its own (docs/PLAN.md decision 70)
            if (auto const interpreter = dep->output.interpreters.find(name); interpreter != dep->output.interpreters.end()) {
                auto run_by = toolchain_program(*dp, interpreter->second);
                if (!run_by) return fail(label + ": the toolchain '" + name + "' is a script of " + interpreter->second + ": " + run_by.error().message);
                interpreted.emplace(program->second.lexically_normal(), *run_by);
            }
        }
    }

    // what the build is given of the cache, through its drive (core/virtual_drives)
    if (!builds_drive_.empty()) {
        auto const shorten = [](slice_dependency& d) { shorten_dependency(d); };
        for (auto& [name, d] : slice.deps) shorten(d);
        for (auto& [name, d] : slice.tool_deps) shorten(d);
        for (auto& [name, program] : built_toolchains) program = virtual_drives::to_virtual(program);
        std::map<fs::path, fs::path> through;
        for (auto const& [program, run_by] : interpreted)
            through.emplace(virtual_drives::to_virtual(program).lexically_normal(), virtual_drives::to_virtual(run_by));
        interpreted = std::move(through);
    }
    fs::path const script = inputs.recipe_dir / "build.lua";
    std::string const script_label = p.library + "/build.lua";
    if (tools) slice.tools_prefix = builds_drive_.empty() ? tools->entry / "prefix" : virtual_drives::to_virtual(tools->entry / "prefix");
    // the programs of the cache this build may run, run outside the AppContainer: one made in it keeps the Low label the
    // container left, and runs at Low integrity, refused the work directory (docs/PLAN.md decisions 181, 185); in it, the
    // label harms nothing and stays
    if (settings_.isolation != build_isolation::sandbox || settings_.sandbox.kind != host_sandbox::mechanism::appcontainer) {
        for (fs::path const& e : used_entries) {
            {
                std::lock_guard const lock{mutex_};
                if (!label_checked_.insert(e).second) continue;
            }
            if (auto ok = clear_low_labels(e / "prefix"); !ok) {
                say("warning: " + ok.error().message + "\n  such a program runs at Low integrity outside the sandbox and may be refused writes; in an elevated prompt: icacls \""
                    + path_to_utf8(plain_path(e / "prefix")) + "\\*\" /setintegritylevel medium /T");
            }
        }
    }

    report_slice(slice_event::kind::building, 0);
    // its line, said by the build that builds it, below (on a terminal the slice is shown below the lines while it builds,
    // docs/PLAN.md decision 59; with -vv the line heads its output): a build waiting for another of this process (the
    // builds of otok publish) says nothing of it (docs/PLAN.md decision 145)
    bool made_here = false;
    // below the lines while it builds (docs/PLAN.md decision 59)
    struct shown_task
    {
        progress_display* display;
        std::uint64_t id;
        ~shown_task()
        {
            on_job_wait({});
            if (display) display->end(id);
        }
    } const shown{settings_.display, settings_.display ? settings_.display->begin(settings_.tag + label + "  " + slice_label(spec), current_priority()) : 0};
    // and what it does now
    auto const show_stage = [&shown](std::string text) {
        if (shown.display) shown.display->stage(shown.id, std::move(text));
    };
    // and whether it waits for a job (docs/PLAN.md decision 61)
    if (shown.display) on_job_wait([display = shown.display, id = shown.id](bool waits, std::string const& what) { display->waiting(id, waits, what); });
    std::string const id = "[" + slice_id(p.id, tool, spec, entry) + "] ";
    bool tell = false;
    {
        std::lock_guard const lock{mutex_};
        tell = !isolation_told_ && settings_.isolation == build_isolation::off;
        isolation_told_ = isolation_told_ || tell;
    }
    if (tell && settings_.isolation == build_isolation::off) {
        say("warning: the sandbox is off (--no-sandbox, OTOK_SANDBOX or 'sandbox' in config.toml): builds are not isolated");
    }
    // never unisolated unless asked (docs/PLAN.md decision 103)
    if (settings_.isolation == build_isolation::unavailable) {
        std::string const& why = settings_.sandbox.why_not;
        std::string const& hint = settings_.sandbox.hint;
        return fail("builds cannot be isolated on this host" + (why.empty() ? std::string{} : ": " + why)
            + (hint.empty() ? std::string{"\nto"} : "\n" + hint + "\nor")
            + " build without the sandbox, unisolated: --no-sandbox, OTOK_SANDBOX=0 or 'sandbox = false' in config.toml");
    }
    // what the container must read outside the cache (docs/PLAN.md decision 109): the programs found installed are known
    // only now; the profile's paths were checked before the builds, so a refusal here is theirs
    {
        std::vector<std::pair<fs::path, std::string>> needed;
        for (fs::path const& path : profile->read_paths) needed.emplace_back(path, "the toolchain of '" + os + "' (" + profile->description + ")");
        if (toolchains) {
            for (auto const& [name, found] : *toolchains) {
                if (slice_needs(name)) needed.emplace_back(found.program.parent_path(), "the toolchain '" + name + "' ('" + path_to_utf8(found.program) + "')");
            }
        }
        if (auto ok = check_sandbox_reads(needed); !ok) return failure(fail(label + " for " + slice_label(spec) + ": " + ok.error().message));
    }
    // before the first sandboxed process, the slices that come meanwhile waiting, so the check counts its own processes;
    // once for the builders running together (otok publish), whose checks would only repeat and disturb each other
    if (settings_.isolation == build_isolation::sandbox && settings_.sandbox.kind == host_sandbox::mechanism::appcontainer
        && !exit_checks_skipped.load()) {
        sandbox_exits_check& check = settings_.announced ? settings_.announced->exits : exits_;
        std::unique_lock lock{check.m};
        if (!check.started) {
            check.started = true;
            lock.unlock();
            check_sandbox_exits();
            lock.lock();
            check.done = true;
            check.cv.notify_all();
        } else if (!check.done) {
            if (shown.display) shown.display->waiting(shown.id, true, "the check of the sandbox");
            check.cv.wait(lock, [&check] { return check.done; });
            if (shown.display) shown.display->waiting(shown.id, false);
        }
    }
    auto const started = std::chrono::steady_clock::now();
    building_since = started;
    fs::path const work = dev ? out.entry : work_root_ / work_name;
    auto const build = [&](fs::path const& staging) -> result<void> {
        made_here = true;
        if (!settings_.display || settings_.verbosity >= 2) say("building " + label + " for " + slice_label(spec));
        // a dev slice keeps source/ and build/ while the rest of its key stays (otok-dev-toml.md 4)
        std::optional<dev_record> record;
        if (dev) {
            record = read_dev_record(work / "dev.toml");
            if (!record || record->key != text) {
                fs::remove_all(long_path(work / "source"), ec);
                fs::remove_all(long_path(work / "build"), ec);
                record = dev_record{};
            }
            for (char const* d : {"prefix", "tmp"}) fs::remove_all(long_path(work / d), ec);
        } else {
            fs::remove_all(long_path(work), ec);
        }
        for (char const* d : {"build", "prefix", "home", "tmp"}) fs::create_directories(work / d);
        // resolved (macOS: /var is a link), as the paths build.lua returns are; through its drive on Windows, where the
        // build sees short paths (core/virtual_drives)
        fs::path const base = builds_drive_.empty() ? fs::canonical(work, ec) : virtual_drives::to_virtual(work);
        // build/ of a dev slice holds the paths it was configured with: seen under others (another virtual drive, or none),
        // configured afresh (otok-dev-toml.md 4)
        if (dev && record->directory != slashed(base)) {
            fs::remove_all(long_path(work / "build"), ec);
            fs::create_directories(work / "build");
        }
        fs::path const log = base / "build.log";
        {
            std::ofstream made{log, std::ios::binary};  // exists even when nothing is logged
            // the letters the build's paths are on, for whoever reads the log
            for (fs::path const& d : drives_) made << "otok: " << path_to_utf8(d.root_name()) << " is " << slashed(virtual_drives::to_real(d)) << "\n";
        }
        // the output of the build as it comes (`-vv`); a dev slice's always, unless `quiet`, each line with its slice, since
        // the slices build at once (otok-dev-toml.md 4)
        std::optional<log_follower> follow;
        if (settings_.verbosity >= 2) follow.emplace(log, [this](std::string const& line) { say(line); });
        else if (dev && !inputs.dev->quiet) follow.emplace(log, [this, &id](std::string const& line) { say(id + line); });
        auto failed = [&](std::string message) -> result<void> {
            bool const shown_log = follow.has_value();
            follow.reset();
            std::string const tail = log_tail(log, 30);
            // the tail was just shown as it came
            if (!tail.empty() && !shown_log) message += "\nthe end of the log:\n" + tail;
            failed_hint = failure_hint(log, profile->hidden_directories);
            if (std::string const thrown = detail::text_of_sandbox_exceptions(detail::sandbox_exceptions(base / "sandbox.log")); !thrown.empty()) {
                failed_hint += (failed_hint.empty() ? "" : "\n") + ("hint: " + thrown);
            }
            if (std::string const wow = text_of_32_bit(suspect_32_bit(detail::programs_32_bit(base / "sandbox.log"))); !wow.empty()) {
                failed_hint += (failed_hint.empty() ? "" : "\n") + ("hint: " + wow);
            }
            if (!failed_hint.empty()) message += "\n" + failed_hint;
            // a dev slice's work directory stays as the failure left it
            message += keep_failure(cache_, work, log, text, work_name, !dev, settings_.keep_build_dirs, !dev, &failed_log);
            return fail(label + " for " + slice_label(spec) + ": " + message);
        };
        // the AppContainer's entry given while the work directory is empty, so what is made in it inherits the entry: given
        // later, it was carried to every file of the source copied there, the other slices waiting for their grants
        // meanwhile (docs/PLAN.md decision 103)
        if (settings_.isolation == build_isolation::sandbox && settings_.sandbox.kind == host_sandbox::mechanism::appcontainer) {
            sandbox_spec own;
            own.writable = {base};
            if (auto ok = grant_sandbox_access(settings_.sandbox, own); !ok) return failed(ok.error().message);
        }

        // a fresh copy of the source, resources with `dest`, patches (DESIGN 6.4); in a dev slice, the trees synchronized
        show_stage("sources");
        std::vector<synced_tree> trees;
        // a working tree of otok.dev.toml: what git does not ignore; a tree of the cache: all of it
        auto const tree_of = [&](fs::path const& from, std::string const& dest, bool working) -> result<synced_tree> {
            if (!working) return synced_tree{from, dest, std::nullopt};
            auto files = files_of_checkout(settings_.git, from, log);
            if (!files) return std::unexpected{files.error()};
            return synced_tree{from, dest, std::move(*files)};
        };
        if (dev) {
            auto tree = tree_of(inputs.source, "", inputs.dev->source);
            if (!tree) return failed("cannot list the files of the source: " + tree.error().message);
            trees.push_back(std::move(*tree));
        } else if (auto ok = copy_tree(inputs.source, base / "source"); !ok) return failed("cannot copy the source: " + ok.error().message);
        std::map<std::string, fs::path> resources;
        for (recipe_resource const& res : rec.resources) {
            if (res.when && !condition_holds(*res.when, options, "", "", arch, environment)) continue;
            auto const r = inputs.resources.find(res.name);
            if (r == inputs.resources.end()) return failed("the resource '" + res.name + "' was not fetched");
            if (!res.dest) {
                // a working tree of otok.dev.toml: a copy in the work directory, which the sandbox reads, the user's tree being
                // closed to it
                if (dev && inputs.dev->resources.contains(res.name)) {
                    fs::path const copy = base / "resources" / path_from_utf8(res.name);
                    if (auto ok = copy_working_tree(settings_.git, r->second, copy, log); !ok) {
                        return failed("cannot copy the resource '" + res.name + "': " + ok.error().message);
                    }
                    resources.emplace(res.name, copy);
                    continue;
                }
                resources.emplace(res.name, builds_drive_.empty() ? r->second : virtual_drives::to_virtual(r->second));
                continue;
            }
            fs::path const dest = base / "source" / path_from_utf8(*res.dest);
            if (dev) {
                auto tree = tree_of(r->second, *res.dest, inputs.dev->resources.contains(res.name));
                if (!tree) return failed("cannot list the files of the resource '" + res.name + "': " + tree.error().message);
                trees.push_back(std::move(*tree));
            } else if (fs::is_directory(r->second, ec)) {
                if (auto ok = copy_tree(r->second, dest); !ok) return failed("cannot place the resource '" + res.name + "': " + ok.error().message);
            } else {
                fs::create_directories(dest.parent_path(), ec);
                fs::copy_file(r->second, dest, fs::copy_options::overwrite_existing, ec);
                if (ec) return failed("cannot place the resource '" + res.name + "': " + ec.message());
            }
            resources.emplace(res.name, dest);
        }
        if (dev) {
            // the patches again when they or a file they touch changed, onto those files as their trees have them
            std::string patches;
            std::set<std::string> touched;
            for (std::string const& patch : rec.source.patches) {
                auto text_of = read_file(inputs.recipe_dir / path_from_utf8(patch));
                if (!text_of) return failed("cannot read the patch '" + patch + "': " + text_of.error().message);
                patches += *text_of;
                touched.merge(patched_files(*text_of));
            }
            dev_record now;
            now.key = text;
            now.directory = slashed(base);
            now.patches = patches.empty() ? std::string{} : sha256_hex(patches);
            std::map<std::string, fs::path> origins;
            bool const new_patches = now.patches != record->patches;
            auto copied = sync_trees(trees, base / "source", *record, now, new_patches ? touched : std::set<std::string>{}, origins);
            if (!copied) return failed("cannot synchronize the sources: " + copied.error().message);
            if (!patches.empty() && (new_patches || std::ranges::any_of(touched, [&](std::string const& f) { return copied->contains(f); }))) {
                for (std::string const& f : touched) {
                    fs::path const to = long_path(base / "source" / path_from_utf8(f));
                    auto const origin = origins.find(f);
                    if (origin == origins.end()) {
                        fs::remove(to, ec);  // made by a patch
                    } else if (!copied->contains(f)) {
                        fs::copy_file(origin->second, to, fs::copy_options::overwrite_existing, ec);
                        if (ec) return failed("cannot copy '" + slashed(origin->second) + "': " + ec.message());
                    }
                }
                // patched again next time, should they fail halfway now
                dev_record unpatched = now;
                unpatched.patches.clear();
                if (auto ok = write_dev_record(work / "dev.toml", unpatched); !ok) return failed(ok.error().message);
                show_stage("patches");
                if (auto ok = apply_patches(rec, inputs.recipe_dir, base / "source", work, log); !ok) return failed(ok.error().message);
            }
            // what source/ holds now, whether the build succeeds or not
            if (auto ok = write_dev_record(work / "dev.toml", now); !ok) return failed(ok.error().message);
        } else {
            if (!rec.source.patches.empty()) show_stage("patches");
            if (auto ok = apply_patches(rec, inputs.recipe_dir, base / "source", work, log); !ok) return failed(ok.error().message);
        }
        // the files of file options, where the sandbox lets the build read them
        std::map<std::string, fs::path> option_copies;
        for (auto const& [name, file] : option_files) {
            fs::path const copy = base / "options" / path_from_utf8(name) / file.filename();
            fs::create_directories(copy.parent_path(), ec);
            fs::copy_file(file, copy, fs::copy_options::overwrite_existing, ec);
            if (ec) return failed("cannot copy the file of option '" + name + "': " + ec.message());
            option_copies.emplace(name, copy);
            slice.option_files.push_back(copy);
        }

        slice.name = slice_name(spec);
        slice.os = os;
        slice.version = rec.version->str();
        slice.headers = headers;
        slice.platform = spec.platform;
        slice.arch = spec.arch;
        if (!spec.environment.compiler.empty() && !headers) {
            slice.environment = spec.environment.text();
            slice.host = std::string{host_machine()};
            slice.host_libc = std::string{host_libc()};
            slice.compiler = spec.environment.compiler;
        }
        slice.triple = profile->triple;
        slice.configuration = spec.both ? std::string{} : spec.configuration;
        if (spec.both) slice.configurations = {"release", "debug"};  // build-lua-api.md 3.6
        slice.linkage = spec.linkage;
        slice.is_tool = tool;
        slice.source = base / "source";
        slice.build = base / "build";
        slice.prefix = base / "prefix";
        slice.recipe = inputs.recipe_dir;
        slice.virtual_paths = !builds_drive_.empty();
        // the AppContainer reads only what otok grants it, in its cache: a recipe of a path elsewhere (the user's working
        // tree, never touched) is a copy in the work directory, as a recipe of git is one in the cache (docs/PLAN.md
        // decision 103)
        if (settings_.isolation == build_isolation::sandbox && settings_.sandbox.kind == host_sandbox::mechanism::appcontainer) {
            std::error_code failure;
            fs::path const root = fs::weakly_canonical(cache_.root(), failure);
            fs::path const dir = fs::weakly_canonical(inputs.recipe_dir, failure);
            if (auto const [r, d] = std::mismatch(root.begin(), root.end(), dir.begin(), dir.end()); r != root.end()) {
                fs::remove_all(long_path(base / "recipe"), failure);
                if (auto ok = copy_tree(inputs.recipe_dir, base / "recipe"); !ok) return failed("cannot copy the recipe: " + ok.error().message);
                slice.recipe = base / "recipe";
            }
        }
        if (!builds_drive_.empty() && slice.recipe == inputs.recipe_dir) slice.recipe = virtual_drives::to_virtual(inputs.recipe_dir);
        slice.resources = resources;
        for (recipe_variable const& v : rec.vars) {
            for (std::string const& selector : {slice_name(spec), platform, os, std::string{"default"}}) {
                if (selector.empty()) continue;
                if (auto it = v.values.find(selector); it != v.values.end()) {
                    slice.vars.emplace(v.name, it->second);
                    break;
                }
            }
        }
        // the most a tool without the jobserver may run; the helpers give it what the slice may hold when it starts
        // (docs/PLAN.md decision 61)
        slice.jobs = std::max<std::int64_t>(1, settings_.jobs);
        // the headers slice: the environment of processes only, without the compilers (build-lua-api.md 3.5)
        if (headers) slice.toolchain.env = headers_slice_env(profile->toolchain.env);
        else slice.toolchain = profile->toolchain;
        // the modules of [system] and those they require, the only ones of the machine pkg-config finds (recipe-toml.md 3.3)
        if (plan.system && !headers) {
            fs::path const dir = slice.build / "otok-system-pkgconfig";
            std::error_code system_ec;
            fs::create_directories(long_path(dir), system_ec);
            if (system_ec) return failed("cannot create '" + slashed(dir) + "': " + system_ec.message());
            for (system_module const& m : plan.system->modules) {
                fs::copy_file(m.file, long_path(dir / path_from_utf8(m.name + ".pc")), fs::copy_options::overwrite_existing, system_ec);
                if (system_ec) return failed("cannot copy '" + slashed(m.file) + "' of [system]: " + system_ec.message());
            }
            slice.toolchain.env["PKG_CONFIG_LIBDIR"] = path_to_utf8(dir);
        }
        // the static archives inside a dynamic library, hidden in it (otok-toml.md 5.2)
        if (!tool && !headers && !building_tools && spec.linkage == "dynamic") {
            auto const archives = detail::hidden_archives(r_, p, c, os, platform, [&](resolved_package const& dp) { return find_built(&dp, false); });
            for (std::string& flag : target->hidden_archive_flags(archives, spec)) slice.toolchain.ldflags.push_back(std::move(flag));
        }
        if (!profile->prefix_map_flag.empty() && !headers) {
            std::string const map = profile->prefix_map_flag + path_to_utf8(base) + "=/otok";
            slice.toolchain.cflags.push_back(map);
            slice.toolchain.cxxflags.push_back(map);
        }
        // the standards after otok's flags and before the project's (otok-toml.md 5.1), in their GNU dialects, which GCC and
        // Clang take without a flag: `asm` and the other extensions stay keywords, as the code of libffi and OpenSSL needs
        // (docs/PLAN.md decision 161); a target of its own names gives them (MSVC's /std:)
        slice.c_standard = standards.c;
        slice.cxx_standard = standards.cxx;
        for (language const l : languages) {
            if (!standards[l]) continue;
            std::string const flag = profile->standard_flag ? profile->standard_flag(l, *standards[l])
                                                            : (l == language::c ? "-std=gnu" : "-std=gnu++") + std::to_string(*standards[l]);
            if (!flag.empty()) (l == language::c ? slice.toolchain.cflags : slice.toolchain.cxxflags).push_back(flag);
            (l == language::c ? slice.meson_c_std : slice.meson_cpp_std) = profile->meson_standard
                ? profile->meson_standard(l, *standards[l]) : (l == language::c ? "gnu" : "gnu++") + std::to_string(*standards[l]);
        }
        // the defines of the dependencies after otok's flags and before the project's (build-lua-api.md 3.1)
        for (std::string const& d : headers ? std::vector<std::string>{} : inherited) {
            slice.toolchain.cflags.push_back("-D" + d);
            slice.toolchain.cxxflags.push_back("-D" + d);
        }
        // the project's flags after otok's (otok-toml.md 4.3), in the arrays and in the environment
        auto const append = [](std::vector<std::string>& to, std::vector<std::string> const& from) { to.insert(to.end(), from.begin(), from.end()); };
        append(slice.toolchain.cflags, project.cflags);
        append(slice.toolchain.cxxflags, project.cxxflags);
        append(slice.toolchain.ldflags, project.ldflags);
        for (auto const& [name, flags] : {std::pair{"CFLAGS", &slice.toolchain.cflags}, std::pair{"CXXFLAGS", &slice.toolchain.cxxflags},
                 std::pair{"LDFLAGS", &slice.toolchain.ldflags}}) {
            std::string joined;
            for (std::string const& f : *flags) joined += (joined.empty() ? "" : " ") + f;
            if (!joined.empty()) set_variable(slice.toolchain.env, name, joined);
        }
        // what the slice builds with (`-v`, docs/PLAN.md decision 59)
        if (settings_.verbosity >= 1) {
            auto const joined = [](std::vector<std::string> const& items) {
                std::string text;
                for (std::string const& item : items) text += (text.empty() ? "" : " ") + item;
                return text;
            };
            std::string values;
            for (auto const& [name, value] : option_keys) values += (values.empty() ? "" : ", ") + name + " = " + value;
            if (!values.empty()) say(id + "options: " + values);
            std::string chosen;
            for (language const l : languages) {
                if (standards[l]) chosen += (chosen.empty() ? "" : ", ") + std::string{language_name(l)} + std::to_string(*standards[l]);
            }
            if (!chosen.empty()) say(id + "standards: " + chosen);
            if (headers) {
                say(id + "a headers slice: no compilers (recipe-toml.md 11.3)");
            } else {
                say(id + "compilers: " + slice.toolchain.cc + ", " + slice.toolchain.cxx);
                say(id + "cflags: " + joined(slice.toolchain.cflags));
                say(id + "cxxflags: " + joined(slice.toolchain.cxxflags));
                say(id + "ldflags: " + joined(slice.toolchain.ldflags));
            }
            say(id + "work directory: " + slashed(base));
            say(id + "slice key: " + hex);
            if (settings_.verbosity == 1) {
                slice.echo = [this, &id, &base](std::string const& command, fs::path const& cwd) {
                    std::string const where = relative_to(cwd, base);
                    say(id + "$ " + command + "  (in " + (where.empty() || where.starts_with("..") ? slashed(cwd) : where) + ")");
                };
            }
        }
        // the home of a build, by the names of every system (Python on Windows asks USERPROFILE)
        for (char const* name : {"HOME", "USERPROFILE"}) set_variable(slice.toolchain.env, name, path_to_utf8(base / "home"));
        for (char const* name : {"TMPDIR", "TEMP", "TMP"}) set_variable(slice.toolchain.env, name, path_to_utf8(base / "tmp"));
        set_variable(slice.toolchain.env, "LANG", "C");
        set_variable(slice.toolchain.env, "SOURCE_DATE_EPOCH", source_date_epoch);
        // Python of the build without the user's modules: those of PYTHONPATH and PYTHONHOME, which an environment
        // captured from the user's (Visual Studio's) brings, and the user's site-packages, which Windows finds in
        // APPDATA, not under HOME (docs/PLAN.md decision 71)
        for (char const* name : {"PYTHONPATH", "PYTHONHOME"}) remove_variable(slice.toolchain.env, name);
        set_variable(slice.toolchain.env, "PYTHONNOUSERSITE", "1");
        // the slice's own jobserver, which the broker fills while its tools use every token (docs/PLAN.md decision 61)
        auto jobs = broker_->attach(current_priority());
        if (!jobs) return failed(jobs.error().message);
        std::shared_ptr<job_broker::lease> const lease = std::move(*jobs);
        set_variable(slice.toolchain.env, "MAKEFLAGS", lease->server().makeflags());
        // shown: the job of the slice and the tokens of its tools
        if (shown.display) {
            shown.display->count_jobs(shown.id, [weak = std::weak_ptr<job_broker::lease>{lease}]() -> std::int64_t {
                auto const l = weak.lock();
                return l ? 1 + l->in_use() : 0;
            });
        }
        // a tool without the jobserver runs as many as nothing before this slice wants
        slice.hold_jobs = [lease](std::int64_t most) -> std::pair<std::int64_t, std::function<void()>> {
            std::int64_t const held = lease->hold(most - 1);
            return {held + 1, [lease, held] { lease->put_back(held); }};
        };
        slice.jobserver_client = [this](std::string const& tool, env_vars const& env) { return jobserver_client(tool, env); };
        // the programs of the toolchains, their directories in PATH and readable with the prefix they are
        // installed in (docs/PLAN.md decision 38)
        std::vector<fs::path> read_paths = profile->read_paths;
        if (toolchains) {
            for (auto const& [name, found] : *toolchains) {
                if (!slice_needs(name)) continue;
                slice.toolchains.emplace(name, found.program);
                append_to_path(slice.toolchain.env, found.program.parent_path());
                read_paths.push_back(found.program.parent_path());
                fs::path const installed = fs::canonical(found.program, ec).parent_path().parent_path();
                // never a directory holding HOME: a program in ~/bin must not open the whole of it
                bool const opens_denied = std::ranges::any_of(settings_.denied_reads, [&](fs::path const& denied) {
                    auto const [a, b] = std::mismatch(installed.begin(), installed.end(), denied.begin(), denied.end());
                    return a == installed.end();
                });
                if (!ec && !opens_denied) read_paths.push_back(installed);
            }
        }
        // and those their recipes built, in the cache, which the sandbox reads
        for (auto const& [name, program] : built_toolchains) {
            slice.toolchains.insert_or_assign(name, program);
            append_to_path(slice.toolchain.env, program.parent_path());
        }
        std::map<std::string, fs::path> system_programs;  // those of the machine run through a recording script
        std::map<std::string, fs::path> launched;  // every script of <work>/bin that runs a program, by name: the program
#ifndef _WIN32
        // the programs that the build's own tools run by name, from PATH (GCC's lto-wrapper runs MAKE, else make; configure
        // runs perl and m4; meson runs ninja): first in PATH, a script for each toolchain of the slice, its program (by the
        // interpreter of a script, the make with the jobserver as it takes it: decision 159), and one for each program of
        // the machine that recipes take from tool recipes and the slice does not declare, which records the call and runs
        // it (docs/PLAN.md decision 160). Of the system directories the build sees the base programs and the target's own
        // alone, through links in <work>/bin; those directories leave PATH, so that what a build finds does not depend on
        // what the machine has installed (decision 176)
        std::map<std::string, fs::path> base_links;
        {
            std::vector<std::string> allowed{detail::base_programs().begin(), detail::base_programs().end()};
            allowed.insert(allowed.end(), profile->system_programs.begin(), profile->system_programs.end());
            std::erase_if(allowed, [&](std::string const& name) { return std::ranges::find(rec.unused_programs, name) != rec.unused_programs.end(); });
            auto visible = detail::hide_system_directories(slice.toolchain.env["PATH"], detail::system_directories(), allowed);
            slice.toolchain.env["PATH"] = std::move(visible.path);
            base_links = std::move(visible.links);
        }
        {
            std::map<std::string, detail::launcher_spec> launchers;
            auto const declare = [&](std::string const& name, fs::path const& program) {
                detail::launcher_spec l{program};
                if (auto const it = interpreted.find(program.lexically_normal()); it != interpreted.end()) l.interpreter = it->second;
                launchers.insert_or_assign(name, std::move(l));
            };
            for (auto const& [name, program] : slice.toolchains) {
                declare(name, program);
                // the programs installed beside it under the names of the list (ctest beside cmake, python3 beside python)
                for (std::string const& other : detail::companion_programs(name)) {
                    std::error_code exists;
                    if (fs::is_regular_file(program.parent_path() / other, exists)) declare(other, program.parent_path() / other);
                }
                // and the other names of the program itself, where nothing beside it has them (icu4c's configure looks
                // for gmake first)
                for (std::string const& other : detail::program_aliases(name)) {
                    if (!launchers.contains(other)) declare(other, program);
                }
            }
            // those the recipe does not use: none, whatever the machine has (docs/PLAN.md decision 162); a script only where
            // the build would find one, a name hidden already left so (decision 176)
            for (std::string const& name : rec.unused_programs) {
                if (!find_program(name, slice.toolchain.env, "/")) continue;
                detail::launcher_spec l;
                l.unused = name;
                launchers.insert_or_assign(name, std::move(l));
            }
            for (std::string const& name : detail::recipe_programs()) {
                if (launchers.contains(name) || std::ranges::find(profile->own_programs, name) != profile->own_programs.end()) continue;
                auto const found = find_program(name, slice.toolchain.env, "/");
                if (!found) continue;  // not on this machine: the build finds none, as before
                detail::launcher_spec l{*found};
                l.recorded_as = name;
                l.record = base / "bin" / undeclared_record;
                launchers.emplace(name, std::move(l));
            }
            for (char const* name : {"make", "gmake"}) {
                if (auto const it = launchers.find(name); it != launchers.end() && it->second.unused.empty()) {
                    it->second.protocol = jobserver_client(path_to_utf8(it->second.program), slice.toolchain.env);
                }
            }
            if (!launchers.empty() || !base_links.empty()) {
                fs::path const dir = base / "bin";
                fs::create_directories(dir, ec);
                fs::remove(dir / undeclared_record, ec);
                // what an earlier build of a kept work directory left (a dev slice): never a script written through a link
                // into the system's directory
                {
                    std::vector<fs::path> stale;
                    for (auto it = fs::directory_iterator{dir, ec}; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
                        std::error_code lec;
                        if (it->is_symlink(lec) || !launchers.contains(path_to_utf8(it->path().filename()))) stale.push_back(it->path());
                    }
                    for (fs::path const& p : stale) fs::remove(p, ec);
                }
                for (auto const& [name, program] : base_links) {
                    if (launchers.contains(name)) continue;
                    fs::create_symlink(program, dir / path_from_utf8(name), ec);
                    if (ec) return failed("cannot link '" + path_to_utf8(dir / path_from_utf8(name)) + "' to '" + path_to_utf8(program) + "': " + ec.message());
                    launched.emplace(name, program);
                }
                for (auto const& [name, l] : launchers) {
                    fs::path const script = dir / path_from_utf8(name);
                    write_if_changed(script, detail::program_launcher(l));
                    fs::permissions(script, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read
                        | fs::perms::others_exec, ec);
                    if (ec) return failed("cannot make '" + path_to_utf8(script) + "' executable: " + ec.message());
                    if (!l.recorded_as.empty()) system_programs.emplace(name, l.program);
                    if (l.unused.empty()) launched.emplace(name, l.program);
                }
                prepend_to_path(slice.toolchain.env, dir);
                if (launchers.contains("make")) set_variable(slice.toolchain.env, "MAKE", path_to_utf8(dir / "make"));
            }
        }
#endif
        // nothing of the compilers in the headers slice (build-lua-api.md 3.5)
        if (!headers) {
            slice.target_fields = profile->target_fields;
            slice.target_tables = profile->target_tables;
            if (!profile->cmake_toolchain.empty()) {
                slice.cmake_toolchain = base / "toolchain.cmake";
                std::string ignored;
#ifndef _WIN32
                // CMake's find_program looks in the bin of its system prefixes besides PATH: those of the machine hidden
                // from the build there too, find_library and find_path left as they are (docs/PLAN.md decision 176)
                std::vector<std::string> dirs{detail::system_directories().begin(), detail::system_directories().end()};
                dirs.insert(dirs.end(), {"/opt/homebrew/bin", "/opt/homebrew/sbin", "/opt/local/bin", "/opt/local/sbin"});
                ignored = "\n# The machine's programs hidden from find_program, as from PATH (build-lua-api.md 5).\n"
                          "list(APPEND CMAKE_SYSTEM_IGNORE_PATH";
                for (std::string const& d : dirs) ignored += " " + d;
                ignored += ")\n";
#endif
                write_if_changed(slice.cmake_toolchain, profile->cmake_toolchain + ignored + cmake_flags(slice.toolchain, slice.c_standard, slice.cxx_standard));
            }
            slice.meson_file = base / "meson.ini";
            auto const pkg_config = slice.toolchains.find("pkg-config");
            auto const machine_file = meson_machine_file(slice.toolchain, profile->meson_host,
                pkg_config == slice.toolchains.end() ? "" : path_to_utf8(pkg_config->second), profile->meson_binaries);
            if (!machine_file) return failed(machine_file.error().message);
            write_if_changed(slice.meson_file, *machine_file);
            slice.meson_cross = !profile->meson_host.empty();
            if (auto const system = profile->meson_host.find("system"); system != profile->meson_host.end()) slice.meson_system = system->second;
            slice.meson_options = profile->meson_options;
            slice.autotools_host = profile->autotools_host;
            slice.autotools_build = profile->autotools_build;
            slice.b2_toolset = profile->b2_toolset;
            slice.b2_version = profile->b2_version;
            slice.b2_properties = profile->b2_properties;
            slice.launcher = settings_.launcher;
        }
        for (auto const& [name, value] : options) {
            option_schema const* o = rec.find_option(name);
            if (!o || o->type != option_type::file) {
                slice.options.emplace(name, value);
            } else if (auto const copy = option_copies.find(name); copy != option_copies.end()) {
                slice.options.emplace(name, option_data{slashed(copy->second)});
            } else {
                slice.options.emplace(name, option_data{false});
            }
        }
        slice.log = log;
        if (settings_.isolation == build_isolation::sandbox) {
            auto const command = sandbox_command_of(base, slice.recipe, read_paths, used_entries, lease->server().fifo());
            if (!command) return failed(command.error().message);
            std::shared_ptr<sandbox_launch const> launch;
            if (settings_.sandbox.kind == host_sandbox::mechanism::appcontainer) {
                // the toolchains outside the cache, whose ancestors the DLL hands (decision 111); the cache's are the work
                // directory's
                std::vector<fs::path> reached;
                auto const cache_root = resolved_path(cache_.root());
                for (fs::path const& path : read_paths) {
                    auto const r = resolved_path(path);
                    if (r && !(cache_root && is_within(*r, *cache_root)) && std::ranges::find(reached, *r) == reached.end()) reached.push_back(*r);
                }
                launch = std::make_shared<sandbox_launch const>(
                    sandbox_launch{settings_.sandbox.container, settings_.sandbox.program, base / "sandbox.log", base, std::move(reached)});
            }
            slice.run = [command = *command, launch](process_spec const& s) -> result<process_exit> {
                // looked up here, so a missing program fails as it does outside the sandbox
                auto program = find_program(s.argv.front(), s.env, s.cwd);
                if (!program) return std::unexpected{program.error()};
                process_spec sandboxed = s;
                sandboxed.argv.front() = path_to_utf8(*program);
                sandboxed.argv.insert(sandboxed.argv.begin(), command.begin(), command.end());
                sandboxed.sandbox = launch;
                return run_process(sandboxed);
            };
        } else if (!builds_drive_.empty()) {
            // unisolated, otok-sandbox.dll alone gives the device map to the children of the build's programs
            auto const launch = std::make_shared<sandbox_launch const>(sandbox_launch{"", settings_.sandbox.program, base / "sandbox.log", base});
            slice.run = [launch](process_spec const& s) -> result<process_exit> {
                auto program = find_program(s.argv.front(), s.env, s.cwd);
                if (!program) return std::unexpected{program.error()};
                process_spec with = s;
                with.argv.front() = path_to_utf8(*program);
                with.sandbox = launch;
                return run_process(with);
            };
        }
        // a toolchain that is a script runs under its interpreter, before the sandbox wraps the command (docs/PLAN.md decision 70)
        if (!interpreted.empty()) {
            slice.run = [run = std::move(slice.run), interpreted](process_spec const& s) -> result<process_exit> {
                auto const it = s.argv.empty() ? interpreted.end() : interpreted.find(path_from_utf8(s.argv.front()).lexically_normal());
                if (it == interpreted.end()) return run(s);
                process_spec with = s;
                with.argv.insert(with.argv.begin(), path_to_utf8(it->second));
                return run(with);
            };
        }
        // between two commands the job goes to a slice before this one that wants it; during one, the slice's tools
        // may want more (docs/PLAN.md decision 61)
        slice.run = [run = std::move(slice.run), lease](process_spec const& s) -> result<process_exit> {
            job_boundary();
            lease->set_running(true, s.env.contains("MAKEFLAGS"));
            auto ran = run(s);
            lease->set_running(false);
            return ran;
        };

        slice.stage = show_stage;
        auto built = run_build_script(script, script_label, entry, slice);
        if (!built) return failed(built.error().message);
        show_stage("checks");
        for (std::string const& w : built->warnings) say("warning: " + label + " " + slice_label(spec) + ": " + w);
        // after a build that passed, with `-v`: harmless ones run in many (b2's msvc.jam runs the 32-bit vswhere.exe of the
        // Visual Studio Installer); a failed build's hint names them always
        if (settings_.verbosity >= 1) {
            if (std::string const wow = text_of_32_bit(detail::programs_32_bit(base / "sandbox.log")); !wow.empty()) {
                say(label + " " + slice_label(spec) + ": " + wow);
            }
        }
        // the headers slice serves products of headers only (recipe-toml.md 11.3)
        if (headers && !built->libraries.empty()) return failed("the headers slice returned libraries (build-lua-api.md 3.5)");
        // a recipe of a tree returns its tree, and only it does (recipe-toml.md 3.2)
        if (!building_tools && rec.tree && !built->tree) return failed("build returned no 'tree', which a recipe of a tree returns (build-lua-api.md 8)");
        if (!building_tools && !rec.tree && built->tree) return failed("build returned 'tree', but its recipe has no consumer = \"tree\" (recipe-toml.md 3.2)");
        // what the target makes of them before anything links against them: Apple's frameworks (otok-toml.md 4.10)
        if (!building_tools && !headers) {
            if (auto ok = target->prepare_libraries(p.library, built->libraries, spec); !ok) return failed(ok.error().message);
        }

        // the results (build-lua-api.md 8): their kinds by the linkage, checked by the target too
        std::vector<std::string> leaks;  // as the host writes them and with `/`, as build.lua sees them
        std::vector<fs::path> leaking{base, work, cache_.root()};
        // the cache on its letter is the root of a drive (`O:\`), whose name alone is in any text ("to:\" of tcltest's
        // messages): each entry of the cache on it is looked for instead
        fs::path const cache_letter = virtual_drives::to_virtual(cache_.root());
        if (cache_letter == cache_letter.root_path()) {
            for (auto it = fs::directory_iterator{cache_.root(), ec}; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
                leaking.push_back(cache_letter / it->path().filename());
            }
            ec.clear();
        } else {
            leaking.push_back(cache_letter);
        }
        for (fs::path const& dir : leaking) {
            leaks.push_back(path_to_utf8(dir));
            leaks.push_back(slashed(dir));
        }
        // names fixed at link time must not lead into this build (docs/PLAN.md decision 31)
        auto const leading = [&](load_names const& names) -> std::optional<std::string> {
            std::vector<std::string> fixed = names.needed;
            fixed.insert(fixed.end(), names.search.begin(), names.search.end());
            fixed.push_back(names.id);
            for (std::string const& fixed_name : fixed) {
                if (std::ranges::any_of(leaks, [&](std::string const& dir) { return fixed_name.find(dir) != std::string::npos; })) return fixed_name;
            }
            return std::nullopt;
        };
        // every binary of a tree is checked as returned libraries and programs are, and no text file of it names this build
        // (build-lua-api.md 8)
        // paths of the scripts of <work>/bin that the build wrote down are those of their programs again (decision 163)
        detail::restore_launched_programs(slice.prefix, base / "bin", launched);
        if (built->tree && !is_within(*built->tree, slice.prefix)) detail::restore_launched_programs(*built->tree, base / "bin", launched);
        // pkg-config files no longer name the prefix (decision 72), before a tree's text files are checked for it
        relocate_pkg_config(slice.prefix);
        std::vector<fs::path> tree_binaries;  // its dynamic libraries and programs, for the check of what they load
        if (built->tree) {
            std::vector<std::string> lowered;
            for (std::string const& l : leaks) lowered.push_back(ascii_lower(l));
            std::vector<std::string> naming;
            fs::path const root = long_path(*built->tree);
            for (auto it = fs::recursive_directory_iterator{root, ec}; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
                std::error_code fec;
                if (it->is_symlink(fec) || !it->is_regular_file(fec)) continue;
                fs::path const file = it->path();
                std::string const in_tree = slashed(file.lexically_relative(root));
                binary_kind const kind = binary_kind_of(file);
                if (kind == binary_kind::elf_shared || kind == binary_kind::macho_dylib) {
                    if (auto const fixed = leading(load_names_of(file))) {
                        return failed("'" + in_tree + "' of the tree names '" + *fixed + "' (an install name, RPATH or NEEDED entry), which leads into "
                            "otok's directories: the consumer's executable must choose where libraries are");
                    }
                    tree_binaries.push_back(file);
                }
                if (kind == binary_kind::archive || kind == binary_kind::elf_shared || kind == binary_kind::macho_dylib) {
                    if (auto ok = target->check_library(file, spec); !ok) return failed("'" + in_tree + "' of the tree: " + ok.error().message);
                } else if (kind == binary_kind::unknown) {
                    auto contents = read_file(file);
                    if (!contents || contents->find('\0') != std::string::npos) continue;  // not text
                    std::string const low = ascii_lower(*contents);
                    if (std::ranges::any_of(lowered, [&](std::string const& dir) { return low.find(dir) != std::string::npos; })) naming.push_back(in_tree);
                }
            }
            if (ec) return failed("cannot read the tree '" + slashed(*built->tree) + "': " + ec.message());
            if (!naming.empty()) {
                std::ranges::sort(naming);
                std::string listed;
                for (std::size_t i = 0; i < naming.size() && i < 10; ++i) listed += "\n  " + naming[i];
                if (naming.size() > 10) listed += "\n  … and " + std::to_string(naming.size() - 10) + " more";
                return failed("text files of the tree name the work directory or otok's cache, which are gone once it is built; the recipe removes "
                    "or fixes them (build-lua-api.md 8):" + listed);
            }
        }
        for (auto const& [name, lib] : built->libraries) {
            std::string const what = "the library '" + name + "' (" + slashed(lib) + ")";
            binary_kind const kind = binary_kind_of(lib);
            auto const runtime = built->runtimes.find(name);
            if (spec.linkage == "static") {
                if (kind != binary_kind::archive) return failed(what + " is not a static archive");
                if (runtime != built->runtimes.end()) return failed("the library '" + name + "' has a runtime, but " + slice_label(spec) + " is built static");
            } else if (runtime != built->runtimes.end()) {
                if (kind != binary_kind::archive) return failed(what + " is " + binary_kind_name(kind) + ", not the import library of a DLL");
                if (binary_kind_of(runtime->second) != binary_kind::pe_dll) return failed("the runtime of '" + name + "' (" + slashed(runtime->second) + ") is not a DLL");
            } else if (kind == binary_kind::pe_dll) {
                return failed(what + " is a DLL: return its import library as link and the DLL as runtime");
            } else if (kind != binary_kind::archive && kind != binary_kind::elf_shared && kind != binary_kind::macho_dylib) {
                return failed(what + " is neither a static archive nor a dynamic library");
            }
            if (kind == binary_kind::elf_shared || kind == binary_kind::macho_dylib) {
                load_names const names = load_names_of(lib);
                if (auto const fixed = leading(names)) {
                    return failed(what + " names '" + *fixed + "' (an install name, RPATH or NEEDED entry), which leads into otok's directories: "
                        + "the consumer's executable must choose where libraries are");
                }
                if (kind == binary_kind::macho_dylib && !names.id.starts_with("@rpath/")) {
                    return failed(what + " has the install name '" + names.id + "', not '@rpath/…': the consumer's executable must choose where it is");
                }
                // the libraries of the slice it needs: found through its own RUNPATH, since the consumer's does
                // not reach them (docs/PLAN.md decision 42)
                std::string const& rpath = slice.toolchain.rpath;
                if (kind == binary_kind::elf_shared && !rpath.empty()) {
                    bool carried = false;
                    for (std::string const& paths : names.search) {
                        for (std::size_t at = 0; at <= paths.size() && !carried;) {
                            std::size_t const end = std::min(paths.find(':', at), paths.size());
                            carried = paths.substr(at, end - at) == rpath;
                            at = end + 1;
                        }
                    }
                    for (std::string const& needed : names.needed) {
                        if (carried || needed.find('/') != std::string::npos) break;
                        bool const sibling = std::ranges::any_of(built->libraries, [&](auto const& other) {
                            return fs::exists(other.second.parent_path() / path_from_utf8(needed), ec);
                        });
                        if (sibling) {
                            return failed(what + " needs '" + needed + "' of its slice, but its RPATH and RUNPATH lack '" + rpath
                                + "', by which it would find it beside itself; the build must set it (slice.toolchain.rpath)");
                        }
                    }
                }
            }
            if (auto ok = target->check_library(lib, spec); !ok) return failed("the library '" + name + "': " + ok.error().message);
        }
        // every library of the products that hold (recipe-toml.md 16): one missing would be missing in the consumer's link
        if (!building_tools) {
            for (product const& prod : rec.products) {
                if (prod.when && !condition_holds(*prod.when, options, os, platform)) continue;
                for (std::string const& name : prod.libraries) {
                    if (!built->libraries.contains(name)) {
                        return failed("build returned no library '" + name + "', which the product '" + prod.name + "' holds");
                    }
                }
            }
        }

        for (auto const& [name, file] : built->data) {
            if (!fs::is_regular_file(file, ec)) return failed("the data file '" + name + "' (" + slashed(file) + ") is not a regular file");
        }
        // the programs of [tool], and only those (recipe-toml.md 3.1)
        if (!building_tools) {
            for (auto const& [name, program] : built->programs) {
                tool_program const* const declared = rec.find_program(name);
                if (!declared) return failed("build returned the program '" + name + "', which [tool] programs does not name");
                if (declared->when && !condition_holds(*declared->when, options, os, "")) {
                    return failed("build returned the program '" + name + "', which [tool] programs has only when " + condition_text(*declared->when));
                }
            }
            // all whose condition holds in the slices of a tool package; a library that is a tool too builds them there only
            // (recipe-toml.md 3.1, 13.2)
            if (tool) {
                for (std::string const& name : programs_on(rec, options, os)) {
                    if (!built->programs.contains(name)) return failed("build returned no program '" + name + "' of [tool] programs");
                }
            }

            // a script's interpreter: a toolchain of this recipe, which the slices of its users find as its build did
            for (auto const& [name, interpreter] : built->interpreters) {
                if (!slice.toolchains.contains(interpreter)) {
                    return failed("the program '" + name + "' runs under '" + interpreter + "', which is not a toolchain of this build ([toolchains])");
                }
            }
        }
        // what its dynamic libraries and programs load: the slice's, a dependency's or the system's, never a library of the
        // machine (build-lua-api.md 8, docs/PLAN.md decision 80)
        if (!building_tools) {
            std::optional<std::set<std::string>> known;  // the file names of the slice's prefix and of the dependencies' library directories
            auto const known_names = [&]() -> std::set<std::string> const& {
                if (known) return *known;
                known.emplace();
                auto const add_dir = [&](fs::path const& dir, bool deep) {
                    std::error_code walk_ec;
                    if (deep) {
                        for (auto it = fs::recursive_directory_iterator{dir, walk_ec}; !walk_ec && it != fs::recursive_directory_iterator{}; it.increment(walk_ec)) {
                            known->insert(path_to_utf8(it->path().filename()));
                        }
                    } else {
                        for (auto it = fs::directory_iterator{dir, walk_ec}; !walk_ec && it != fs::directory_iterator{}; it.increment(walk_ec)) {
                            known->insert(path_to_utf8(it->path().filename()));
                        }
                    }
                };
                // a dynamic library is known by its install name too, which the target may have given it (otok-toml.md 4.10)
                auto const add_install_name = [&](fs::path const& lib) {
                    if (binary_kind_of(lib) != binary_kind::macho_dylib) return;
                    std::string const id = load_names_of(lib).id;
                    if (!id.empty()) known->insert(id.substr(id.rfind('/') + 1));
                };
                add_dir(slice.prefix, true);
                for (auto const& [name, lib] : built->libraries) add_install_name(lib);
                // the dependencies, direct or not, built before this slice
                std::vector<std::string> pending = p.dependencies;
                std::set<std::string> visited;
                while (!pending.empty()) {
                    std::string const library = std::move(pending.back());
                    pending.pop_back();
                    if (!visited.insert(library).second) continue;
                    resolved_package const* dp = tool ? r_.find_tool(library) : r_.find(library, p.target);
                    built_slice const* dep = find_built(dp, tool);
                    if (!dp || !dep) continue;
                    for (auto const& [name, lib] : dep->output.libraries) {
                        add_dir(lib.parent_path(), false);
                        add_install_name(lib);
                    }
                    for (auto const& [name, runtime] : dep->output.runtimes) add_dir(runtime.parent_path(), false);
                    // a tree's libraries are its files: Qt SVG's libQt6Svg loads libQt6Gui of qtbase's tree (recipe-toml.md 3.2)
                    if (dep->output.tree) add_dir(*dep->output.tree, true);
                    pending.insert(pending.end(), dp->dependencies.begin(), dp->dependencies.end());
                }
                return *known;
            };
            // a library of the products' `link` (recipe-toml.md 11), of `[tool] link` (3.1) or of `[tree] link` (3.2): `z` is libz.so.1
            // or libz.1.dylib
            auto const linked = [&](std::string const& file) {
                auto const names = [&](product_link const& l) { return file.starts_with("lib" + l.library + "."); };
                // or one the modules of [system] link (recipe-toml.md 3.3)
                if (plan.system && std::ranges::any_of(plan.system->libraries, [&](std::string const& l) { return file.starts_with("lib" + l + "."); })) {
                    return true;
                }
                return std::ranges::any_of(rec.tool_link_libraries, names) || std::ranges::any_of(rec.tree_link_libraries, names)
                    || std::ranges::any_of(rec.products, [&](product const& prod) { return std::ranges::any_of(prod.link_libraries, names); });
            };
            std::vector<std::pair<std::string, fs::path>> loading;
            for (auto const& [name, lib] : built->libraries) loading.emplace_back("the library '" + name + "'", lib);
            for (auto const& [name, program] : built->programs) loading.emplace_back("the program '" + name + "'", program);
            for (fs::path const& file : tree_binaries) loading.emplace_back("'" + slashed(file.lexically_relative(long_path(*built->tree))) + "' of the tree", file);
            for (auto const& [what, file] : loading) {
                for (std::string const& loaded : load_names_of(file).needed) {
                    if (target->system_library(loaded, spec)) continue;
                    // found by its name: without a directory, or in a directory the loader chooses (Mach-O)
                    std::string name;
                    if (loaded.find('/') == std::string::npos) name = loaded;
                    else if (loaded.starts_with("@rpath/") || loaded.starts_with("@loader_path/") || loaded.starts_with("@executable_path/")) name = loaded.substr(loaded.rfind('/') + 1);
                    if (!name.empty() && (known_names().contains(name) || linked(name))) continue;
                    return failed(what + " (" + slashed(file) + ") loads '" + loaded + "', which is neither its slice's, nor a dependency's, nor the system's: "
                        + "a library of the build machine, or of a dependency the recipe does not declare; an interface of the system "
                        + (rec.tree ? std::string{"taken from the machine as it is (xcb, fontconfig, GL) is named in [tree] link (recipe-toml.md 3.2)"}
                                    : std::string{"taken from the machine as it is (crypt, pam) is named in 'link' of a product or in [tool] link "
                                                  "(recipe-toml.md 3.1, 11)"}));
                }
            }
        }


        // the programs of the machine it ran without declaring them, kept in the entry for the commands to tell (docs/PLAN.md
        // decision 160)
        if (!system_programs.empty()) {
            std::istringstream calls{read_file(base / "bin" / undeclared_record).value_or("")};
            for (std::string name; std::getline(calls, name);) {
                if (auto const it = system_programs.find(name); it != system_programs.end()) built->undeclared.emplace(name, it->second);
            }
        }
        // before the prefix moves: an entry whose result.toml would be damaged is never made (cache.md 6.2)
        auto const result_text = detail::write_result(*built, slice.prefix, slice.virtual_paths);
        if (!result_text) return failed(result_text.error().message);
        if (dev) {
            // the entry is the work directory, last used now (cache.md 9)
            std::ofstream{base / "result.toml", std::ios::binary} << *result_text;
            std::ofstream{base / "key.txt", std::ios::binary} << text;
            follow.reset();
            fs::last_write_time(work, fs::file_time_type::clock::now(), ec);
            return {};
        }
        fs::create_directories(long_path(staging), ec);
        rename_path(virtual_drives::to_real(slice.prefix), staging / "prefix", ec);
        if (ec) return failed("cannot move the prefix into the cache: " + ec.message());
        std::ofstream{long_path(staging / "result.toml"), std::ios::binary} << *result_text;
        std::ofstream{long_path(staging / "key.txt"), std::ios::binary} << text;
        // the license files, so that packaging needs no source (cache.md 7.1, 12)
        fs::create_directories(long_path(staging / "licenses"), ec);
        for (license_entry const& file : rec.license_files) {
            fs::path const to = staging / "licenses" / path_from_utf8(file.path);
            fs::create_directories(long_path(to.parent_path()), ec);
            fs::path const from = (file.in_recipe ? inputs.recipe_dir : inputs.source) / path_from_utf8(file.path);
            fs::copy_file(long_path(from), long_path(to), fs::copy_options::overwrite_existing, ec);
            if (ec) return failed("cannot copy the license file '" + file.path + "': " + ec.message());
        }
        follow.reset();
        fs::copy_file(long_path(log), long_path(staging / "build.log"), ec);
        fs::remove_all(long_path(work), ec);
        return {};
    };
    result<void> made;
    entry_wait waited = entry_wait::none;
    if (dev) {
        // one otok at a time in the work directory
        fs::create_directories(work.parent_path(), ec);
        auto held = file_lock::acquire(path_from_utf8(path_to_utf8(work) + ".lock"),
            [&] { say("note: waiting for another otok building " + label + " for " + slice_label(spec)); });
        made = held ? build({}) : result<void>{std::unexpected{held.error()}};
    } else {
        if (auto ensured = cache_.ensure(out.entry, "building " + label + " for " + slice_label(spec), build, &waited); !ensured) made = std::unexpected{ensured.error()};
    }
    if (!made) return failure(std::unexpected{made.error()});
    if (dev) {
        // dependents see it by its output (cache-key.md 3)
        auto hash = tree_hash(out.entry / "prefix", tree_links::record);
        if (!hash) return failure(fail(label + " for " + slice_label(spec) + ": cannot hash its output: " + hash.error().message));
        out.key = "dev:" + *hash;
    }
    auto result = read_result(out.entry);
    if (!result) return failure(std::unexpected{result.error()});
    out.output = std::move(*result);
    std::chrono::duration<double> const took = std::chrono::steady_clock::now() - started;
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%.1f", took.count());
    if (shown.display) shown.display->end(shown.id);  // off the display before its line
    report_slice(slice_event::kind::built, took.count());
    std::string const done = slice_done(p.id, tool, entry);
    if (made_here || waited == entry_wait::other_process)
        say("built " + label + " for " + slice_label(spec) + (dev ? " (dev: " + inputs.dev->label + ")" : std::string{}) + " (" + seconds + " s)" + done);
    // to the stores that take it (cache.md 12.3): never a dev slice or one depending on a dev slice, whose key the plan
    // could not know
    if (!dev && !settings_.stores.empty()) {
        std::string const own = headers ? headers_slice_id(p.id) : slice_id(p.id, tool, spec, entry);
        std::optional<dependency_key> mine;
        {
            std::lock_guard lock{mutex_};
            if (auto const it = planned_.find(own); it != planned_.end()) mine = it->second;
        }
        if (mine && mine->known && mine->key == hex) {
            push_to_stores(hex, out.entry, mine->local, label + " for " + slice_label(spec), plan.profile.reproducible);
        }
    }
    return out;
}

}
