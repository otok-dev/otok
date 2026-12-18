// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#include "otok/cache/shared.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <vector>

#include <toml++/toml.hpp>

#include "otok/core/build_info.hpp"
#include "otok/core/fs.hpp"
#include "otok/core/process.hpp"
#include "otok/core/sha256.hpp"
#include "otok/fetch/http.hpp"

#ifdef _WIN32
#   include <windows.h>
#else
#   include <unistd.h>
#endif

namespace otok {

namespace fs = std::filesystem;

namespace {

std::string toml_quoted(std::string const& s)
{
    std::string out = "\"";
    for (char const c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) continue;  // nothing of the kind in what otok writes
        out += c;
    }
    return out + "\"";
}

bool is_hex64(std::string_view s)
{
    return s.size() == 64 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string utc_now()
{
    std::time_t const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts{};
#ifdef _WIN32
    gmtime_s(&parts, &now);
#else
    gmtime_r(&now, &parts);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &parts);
    return text;
}

// A name of its own in the store's tmp/ for each file this process writes there.
std::string temporary_name()
{
    static std::atomic<unsigned> written{0};
    auto const ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(current_process_id()) + "-" + std::to_string(++written) + "-" + std::to_string(ticks) + ".tmp";
}

}

std::string descriptor_text(entry_descriptor const& d)
{
    std::string text = "format = " + std::to_string(d.parts.empty() ? descriptor_format : parted_descriptor_format) + "\n";
    text += "archive = " + toml_quoted(d.archive) + "\n";
    text += "size = " + std::to_string(d.size) + "\n";
    if (!d.parts.empty()) {
        text += "parts = [";
        for (std::size_t i = 0; i < d.parts.size(); ++i) text += (i ? ", " : "") + toml_quoted(d.parts[i]);
        text += "]\n";
    }
    text += "pushed-by = " + toml_quoted(d.pushed_by) + "\n";
    text += "machine = " + toml_quoted(d.machine) + "\n";
    text += "otok = " + toml_quoted(d.otok) + "\n";
    if (!d.time.empty()) text += "time = " + d.time + "\n";
    return text;
}

result<entry_descriptor> read_descriptor(std::string_view text, std::string const& where)
{
    toml::table t;
    try {
        t = toml::parse(text);
    } catch (toml::parse_error const& e) {
        return fail("the descriptor " + where + " is not TOML: " + std::string{e.description()});
    }
    auto const format = t["format"].value<std::int64_t>();
    if (!format) return fail("the descriptor " + where + " has no 'format'");
    if (*format != descriptor_format && *format != parted_descriptor_format) {
        return fail("the descriptor " + where + " has the format " + std::to_string(*format) + ", which this otok does not read");
    }
    entry_descriptor d;
    d.archive = t["archive"].value_or(std::string{});
    if (!is_hex64(d.archive)) return fail("the descriptor " + where + " has no 'archive' of 64 hex digits");
    auto const size = t["size"].value<std::int64_t>();
    if (!size || *size < 0) return fail("the descriptor " + where + " has no 'size'");
    d.size = static_cast<std::uint64_t>(*size);
    // its parts (cache.md 12.6): a descriptor of format 1 names the archive itself, whatever else it says
    if (*format == parted_descriptor_format) {
        toml::array const* parts = t["parts"].as_array();
        if (!parts || parts->empty()) return fail("the descriptor " + where + " has no 'parts'");
        for (toml::node const& part : *parts) {
            auto const hash = part.value<std::string>();
            if (!hash || !is_hex64(*hash)) return fail("the descriptor " + where + " has a part that is not 64 hex digits");
            d.parts.push_back(*hash);
        }
    }
    d.pushed_by = t["pushed-by"].value_or(std::string{});
    d.machine = t["machine"].value_or(std::string{});
    d.otok = t["otok"].value_or(std::string{});
    if (auto const time = t["time"].value<toml::date_time>()) {
        char text_of[32];
        std::snprintf(text_of, sizeof text_of, "%04d-%02d-%02dT%02d:%02d:%02dZ", static_cast<int>(time->date.year), static_cast<int>(time->date.month),
            static_cast<int>(time->date.day), static_cast<int>(time->time.hour), static_cast<int>(time->time.minute), static_cast<int>(time->time.second));
        d.time = text_of;
    }
    return d;
}

std::string parted_input_key(std::string const& sha256)
{
    return sha256_hex("parts:" + sha256);
}

std::string host_name()
{
#ifdef _WIN32
    wchar_t name[256];
    DWORD size = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &size)) return {};
    return path_to_utf8(fs::path{std::wstring{name, size}});
#else
    char name[256] = {};
    if (gethostname(name, sizeof name - 1) != 0) return {};
    return name;
#endif
}

entry_descriptor describe_push(archive_written const& archive, std::string pushed_by)
{
    entry_descriptor d;
    d.archive = archive.sha256;
    d.size = archive.size;
    d.pushed_by = std::move(pushed_by);
    d.machine = host_name();
    d.otok = std::string{build_info::version};
    d.time = utc_now();
    return d;
}

struct shared_store::state
{
    std::string url;
    std::string token;
    fs::path directory;         // a file: store; empty: HTTP
    std::uint64_t part_size = 0;  // what is larger is cut into parts of this size (cache.md 12.6); 0: never
    std::string base;           // an HTTP store: its URL without a final `/`
    http_transport transport;   // an HTTP store's requests

    // What an HTTP store failed at (cache.md 12.2): reads (lookups, downloads) and pushes counted apart, each kind given up for the
    // command after `failures_allowed` failures in a row, a success of that kind starting the count again.
    enum class kind { read, push };
    static constexpr int failures_allowed = 3;
    struct failures
    {
        std::atomic<int> in_a_row{0};
        std::atomic<bool> given_up{false};
    };
    mutable failures reads, pushes;

    failures& of(kind k) const { return k == kind::read ? reads : pushes; }
    bool given_up(kind k) const { return of(k).given_up; }
    void succeeded(kind k) const { of(k).in_a_row = 0; }

    // What an HTTP store holds, as this command found or put there: not asked or sent again (cache.md 12.3). One upload of a
    // name at a time: a second one waits for the first and finds it there.
    mutable std::mutex known_mutex;
    mutable std::set<std::string> known_cas;
    mutable std::map<std::string, entry_descriptor> known_ac;
    mutable std::map<std::string, std::shared_ptr<std::mutex>> sending;

    std::unique_lock<std::mutex> sending_lock(std::string const& name) const
    {
        std::shared_ptr<std::mutex> m;
        {
            std::lock_guard lock{known_mutex};
            auto& slot = sending[name];
            if (!slot) slot = std::make_shared<std::mutex>();
            m = slot;
        }
        // the map keeps the mutex alive for the command
        return std::unique_lock{*m};
    }
    bool has_cas(std::string const& sha256) const
    {
        std::lock_guard lock{known_mutex};
        return known_cas.contains(sha256);
    }
    void add_cas(std::string const& sha256) const
    {
        std::lock_guard lock{known_mutex};
        known_cas.insert(sha256);
    }
    std::optional<entry_descriptor> ac(std::string const& key) const
    {
        std::lock_guard lock{known_mutex};
        auto const it = known_ac.find(key);
        if (it == known_ac.end()) return std::nullopt;
        return it->second;
    }
    void add_ac(std::string const& key, entry_descriptor d) const
    {
        std::lock_guard lock{known_mutex};
        known_ac.insert_or_assign(key, std::move(d));
    }

    std::string where() const { return "the build cache '" + url + "'"; }

    std::unexpected<error> given_up_error(kind k) const
    {
        return std::unexpected{error{where() + (k == kind::read ? " is not asked again in this command" : " is not pushed to again in this command")}};
    }

    result<http_reply> call(std::string method, std::string const& path, std::vector<std::string> headers = {}, fs::path upload = {},
        fs::path download = {}) const
    {
        http_exchange request;
        request.method = std::move(method);
        request.url = base + "/" + path;
        request.headers = std::move(headers);
        // never in a message: errors name the method and the URL alone
        if (!token.empty()) request.headers.push_back("Authorization: Bearer " + token);
        request.upload = std::move(upload);
        request.download = std::move(download);
        // a GET may be sent to an object store's presigned URL, a PUT never elsewhere
        request.follow_redirects = request.method == "GET" || request.method == "HEAD";
        // a connection refused once is not yet a store out of reach (cache.md 12.2)
        request.retry_connect = true;
        return transport(request);
    }

    // A request of kind `k` that went wrong; the last of `failures_allowed` in a row gives that kind up for the command.
    std::unexpected<error> broken(std::string const& what, kind k) const
    {
        failures& f = of(k);
        // said once: requests under way at the same moment may fail after it
        if (++f.in_a_row != failures_allowed) return std::unexpected{error{where() + ": " + what}};
        f.given_up = true;
        return std::unexpected{error{where() + ": " + what + "; " + std::to_string(failures_allowed)
            + (k == kind::read ? " failures in a row: it is not asked again in this command" : " failed pushes in a row: it is not pushed to again in this command")}};
    }
};

shared_store::shared_store(std::shared_ptr<state const> s) : state_{std::move(s)} {}

result<shared_store> shared_store::open(std::string const& url, std::string token, http_transport transport, http_settings settings,
    std::uint64_t part_size)
{
    auto s = std::make_shared<state>();
    s->url = url;
    s->part_size = part_size;
    s->token = std::move(token);
    if (url.starts_with("https://") || url.starts_with("http://")) {
        s->base = url;
        while (s->base.ends_with('/')) s->base.pop_back();
        s->transport = transport ? std::move(transport)
                                 : http_transport{[settings = std::move(settings)](http_exchange const& r) { return http_call(r, settings); }};
        return shared_store{std::move(s)};
    }
    auto const dir = file_url_path(url);
    if (!dir) return fail("the build cache '" + url + "' is not a file: URL of this machine");
    std::error_code ec;
    if (!fs::is_directory(long_path(*dir), ec)) return fail("the build cache '" + url + "': '" + path_to_utf8(*dir) + "' is not a directory");
    s->directory = *dir;
    return shared_store{std::move(s)};
}

std::string const& shared_store::url() const noexcept
{
    return state_->url;
}

result<std::optional<entry_descriptor>> shared_store::lookup(std::string const& key) const
{
    state const& s = *state_;
    std::string text;
    if (s.directory.empty()) {
        if (auto known = s.ac(key)) return known;
        if (s.given_up(state::kind::read)) return std::optional<entry_descriptor>{};
        auto reply = s.call("GET", "ac/" + key);
        if (!reply) return s.broken(reply.error().message, state::kind::read);
        if (reply->status != 200 && reply->status != 404) return s.broken("GET ac/" + key + ": " + http_status_text(reply->status), state::kind::read);
        s.succeeded(state::kind::read);
        if (reply->status == 404) return std::optional<entry_descriptor>{};
        auto d = read_descriptor(reply->body, "ac/" + key + " of " + s.where());
        if (!d) return std::unexpected{d.error()};
        s.add_ac(key, *d);
        return std::optional<entry_descriptor>{std::move(*d)};
    } else {
        fs::path const file = s.directory / "ac" / key;
        std::error_code ec;
        if (!fs::exists(long_path(file), ec)) return std::optional<entry_descriptor>{};
        auto read = read_file(file);
        if (!read) return fail(s.where() + ": " + read.error().message);
        text = std::move(*read);
        // its last use, by which the store may be pruned (cache.md 12.1); a read-only store keeps its time
        auto const time = fs::last_write_time(long_path(file), ec);
        if (!ec && fs::file_time_type::clock::now() - time > std::chrono::hours{24}) fs::last_write_time(long_path(file), fs::file_time_type::clock::now(), ec);
    }
    auto d = read_descriptor(text, "ac/" + key + " of " + s.where());
    if (!d) return std::unexpected{d.error()};
    return std::optional<entry_descriptor>{std::move(*d)};
}

result<void> shared_store::download(entry_descriptor const& d, fs::path const& file) const
{
    state const& s = *state_;
    std::error_code ec;
    fs::remove(long_path(file), ec);
    if (s.directory.empty() && s.given_up(state::kind::read)) return s.given_up_error(state::kind::read);
    if (!d.parts.empty()) {
        // the parts in order, each appended to `file` (cache.md 12.6)
        fs::path const piece = file.parent_path() / (path_to_utf8(file.filename()) + ".part");
        auto const failed = [&](std::unexpected<error> e) {
            fs::remove(long_path(piece), ec);
            fs::remove(long_path(file), ec);
            return e;
        };
        std::ofstream out{long_path(file), std::ios::binary};
        if (!out) return fail("cannot write '" + path_to_utf8(file) + "'");
        for (std::string const& part : d.parts) {
            fs::path from = s.directory / "cas" / part;
            if (s.directory.empty()) {
                auto reply = s.call("GET", "cas/" + part, {}, {}, piece);
                if (reply && reply->status == 404) {
                    out.close();
                    return failed(fail(s.where() + ": cas/" + part + ", a part of cas/" + d.archive + ", is missing"));
                }
                if (!reply || reply->status != 200) {
                    out.close();
                    return failed(s.broken(!reply ? reply.error().message : "GET cas/" + part + ": " + http_status_text(reply->status), state::kind::read));
                }
                from = piece;
            } else if (!fs::exists(long_path(from), ec)) {
                out.close();
                return failed(fail(s.where() + ": cas/" + part + ", a part of cas/" + d.archive + ", is missing"));
            }
            std::ifstream in{long_path(from), std::ios::binary};
            out << in.rdbuf();
            if (!in || !out) {
                out.close();
                return failed(fail(s.where() + ": cannot join cas/" + part + " into '" + path_to_utf8(file) + "'"));
            }
        }
        out.close();
        fs::remove(long_path(piece), ec);
        if (!out) return failed(fail("cannot write '" + path_to_utf8(file) + "'"));
    } else if (s.directory.empty()) {
        auto reply = s.call("GET", "cas/" + d.archive, {}, {}, file);
        if (!reply || reply->status != 200) {
            fs::remove(long_path(file), ec);
            return s.broken(!reply ? reply.error().message : "GET cas/" + d.archive + ": " + http_status_text(reply->status), state::kind::read);
        }
    } else {
        fs::copy_file(long_path(s.directory / "cas" / d.archive), long_path(file), ec);
        if (ec) return fail(s.where() + ": cannot copy cas/" + d.archive + ": " + ec.message());
    }
    std::uintmax_t const size = fs::file_size(long_path(file), ec);
    auto hash = sha256_file(file);
    if (!hash || ec || size != d.size || *hash != d.archive) {
        fs::remove(long_path(file), ec);
        return fail(s.where() + ": cas/" + d.archive + " does not have the SHA-256 and size its descriptor names");
    }
    if (s.directory.empty()) {
        s.succeeded(state::kind::read);
        s.add_cas(d.archive);
        for (std::string const& part : d.parts) s.add_cas(part);
    }
    return {};
}

namespace {

// A PUT answered: written (2xx), or there already (412, If-None-Match: *).
bool written(long status)
{
    return status >= 200 && status < 300;
}

}

// cas/<sha256> of the store `s` from `file`, when it has none: true when this upload added it (cache.md 12.3, 12.5).
result<bool> shared_store::put_cas(std::string const& sha256, fs::path const& file, std::string const& content_type) const
{
    state const& s = *state_;
    if (s.directory.empty()) {
        using kind = state::kind;
        if (s.has_cas(sha256)) return false;
        auto const sending = s.sending_lock("cas/" + sha256);
        if (s.has_cas(sha256)) return false;  // sent by another thread meanwhile
        if (s.given_up(kind::push)) return s.given_up_error(kind::push);
        auto stored = s.call("HEAD", "cas/" + sha256);
        if (!stored) return s.broken(stored.error().message, kind::push);
        bool added = false;
        if (stored->status != 200) {
            auto put = s.call("PUT", "cas/" + sha256, {"If-None-Match: *", "Content-Type: " + content_type}, file);
            if (!put) return s.broken(put.error().message, kind::push);
            if (put->status != 412 && !written(put->status)) return s.broken("PUT cas/" + sha256 + ": " + http_status_text(put->status), kind::push);
            added = put->status != 412;
        }
        s.succeeded(kind::push);
        s.add_cas(sha256);
        return added;
    }
    fs::path const& base = s.directory;
    std::error_code ec;
    for (char const* dir : {"cas", "tmp"}) {
        fs::create_directories(long_path(base / dir), ec);
        if (ec) return fail(s.where() + ": cannot create " + dir + "/: " + ec.message());
    }
    fs::path const stored = base / "cas" / sha256;
    if (fs::exists(long_path(stored), ec)) return false;
    fs::path const temporary = base / "tmp" / temporary_name();
    fs::copy_file(long_path(file), long_path(temporary), ec);
    if (ec) {
        fs::remove(long_path(temporary), ec);
        return fail(s.where() + ": cannot write cas/" + sha256 + ": " + ec.message());
    }
    // the modes of every file of the store, whatever the copied one had (git's packs are read only)
    fs::permissions(long_path(temporary), fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read, ec);
    auto moved = move_file_if_absent(temporary, stored);
    if (!moved || !*moved) fs::remove(long_path(temporary), ec);
    if (!moved) return fail(s.where() + ": " + moved.error().message);
    return *moved;
}

// `file`, of `d.size` bytes, as parts of the store's part size in cas/, written into `tmp` one at a time; their names into
// `d.parts` (cache.md 12.6).
result<void> shared_store::put_parts(fs::path const& file, fs::path const& tmp, entry_descriptor& d) const
{
    state const& s = *state_;
    d.parts.clear();
    std::ifstream in{long_path(file), std::ios::binary};
    if (!in) return fail("cannot read '" + path_to_utf8(file) + "'");
    fs::path const piece = tmp / (path_to_utf8(file.filename()) + ".part");
    std::error_code ec;
    std::vector<char> buffer(std::size_t{1} << 20);
    std::uint64_t done = 0;
    while (done < d.size) {
        std::uint64_t const length = std::min<std::uint64_t>(s.part_size, d.size - done);
        std::uint64_t written = 0;
        {
            std::ofstream out{long_path(piece), std::ios::binary | std::ios::trunc};
            while (out && written < length) {
                auto const chunk = static_cast<std::streamsize>(std::min<std::uint64_t>(buffer.size(), length - written));
                in.read(buffer.data(), chunk);
                if (in.gcount() != chunk) break;
                out.write(buffer.data(), chunk);
                written += static_cast<std::uint64_t>(chunk);
            }
            out.close();
            if (!out) written = 0;
        }
        auto hash = written == length ? sha256_file(piece) : fail("cannot cut '" + path_to_utf8(file) + "' into parts");
        auto stored = hash ? put_cas(*hash, piece, "application/octet-stream") : std::unexpected{hash.error()};
        fs::remove(long_path(piece), ec);
        if (!stored) return std::unexpected{stored.error()};
        d.parts.push_back(*hash);
        done += length;
    }
    return {};
}

result<bool> shared_store::fetch_file(std::string const& sha256, fs::path const& file) const
{
    state const& s = *state_;
    std::error_code ec;
    fs::remove(long_path(file), ec);
    bool whole = false;
    if (s.directory.empty()) {
        if (s.given_up(state::kind::read)) return false;
        auto reply = s.call("GET", "cas/" + sha256, {}, {}, file);
        if (!reply || (reply->status != 200 && reply->status != 404)) {
            fs::remove(long_path(file), ec);
            return s.broken(!reply ? reply.error().message : "GET cas/" + sha256 + ": " + http_status_text(reply->status), state::kind::read);
        }
        s.succeeded(state::kind::read);
        whole = reply->status == 200;
        if (!whole) fs::remove(long_path(file), ec);
    } else {
        fs::path const stored = s.directory / "cas" / sha256;
        if (fs::exists(long_path(stored), ec)) {
            fs::copy_file(long_path(stored), long_path(file), ec);
            if (ec) {
                fs::remove(long_path(file), ec);
                return fail(s.where() + ": cannot copy cas/" + sha256 + ": " + ec.message());
            }
            // its last use, by which the store may be pruned (cache.md 12.1)
            auto const time = fs::last_write_time(long_path(stored), ec);
            if (!ec && fs::file_time_type::clock::now() - time > std::chrono::hours{24}) fs::last_write_time(long_path(stored), fs::file_time_type::clock::now(), ec);
            whole = true;
        }
    }
    if (!whole) {
        // cut into parts, which its descriptor names (cache.md 12.6)
        std::string const key = parted_input_key(sha256);
        auto found = lookup(key);
        if (!found) return std::unexpected{found.error()};
        if (!*found) return false;
        if ((*found)->archive != sha256 || (*found)->parts.empty()) return fail(s.where() + ": ac/" + key + " does not name the parts of cas/" + sha256);
        // checked against its SHA-256 and size there
        if (auto ok = download(**found, file); !ok) return std::unexpected{ok.error()};
        return true;
    }
    auto hash = sha256_file(file);
    if (!hash || *hash != sha256) {
        fs::remove(long_path(file), ec);
        return fail(s.where() + ": cas/" + sha256 + " does not have that SHA-256");
    }
    if (s.directory.empty()) s.add_cas(sha256);
    return true;
}

result<bool> shared_store::put_file(std::string const& sha256, fs::path const& file, fs::path const& tmp, std::string const& pushed_by) const
{
    state const& s = *state_;
    std::error_code ec;
    std::uintmax_t const size = fs::file_size(long_path(file), ec);
    if (ec) return fail("cannot read '" + path_to_utf8(file) + "': " + ec.message());
    if (s.part_size == 0 || size <= s.part_size) return put_cas(sha256, file, "application/octet-stream");
    // cut into parts (cache.md 12.6), unless the store has it whole: pushed by a machine that does not cut
    if (s.directory.empty()) {
        if (s.has_cas(sha256)) return false;
        if (s.given_up(state::kind::push)) return s.given_up_error(state::kind::push);
        auto stored = s.call("HEAD", "cas/" + sha256);
        if (!stored) return s.broken(stored.error().message, state::kind::push);
        if (stored->status == 200) {
            s.succeeded(state::kind::push);
            s.add_cas(sha256);
            return false;
        }
    } else if (fs::exists(long_path(s.directory / "cas" / sha256), ec)) {
        return false;
    }
    entry_descriptor const d = describe_push(archive_written{sha256, size}, pushed_by);
    auto pushed = push_to(parted_input_key(sha256), file, d, tmp.empty() ? file.parent_path() : tmp, "application/octet-stream");
    if (!pushed) return std::unexpected{pushed.error()};
    return pushed->added;
}

result<push_outcome> shared_store::push(std::string const& key, fs::path const& archive, entry_descriptor const& d) const
{
    return push_to(key, archive, d, archive.parent_path(), "application/zstd");
}

// `file` as cas/<d.archive>, or as parts when it is larger than the part size, then `d` as ac/<key>, each only when absent;
// files of the upload are written into `tmp`.
result<push_outcome> shared_store::push_to(std::string const& key, fs::path const& file, entry_descriptor const& d, fs::path const& tmp,
    std::string const& content_type) const
{
    state const& s = *state_;
    push_outcome out;
    // the descriptor there already: nothing to upload, the contents compared
    auto const compare = [&](std::string const& text) {
        auto other = read_descriptor(text, "ac/" + key + " of " + s.where());
        if (other && other->archive != d.archive) out.other = std::move(*other);
    };
    // the archive, or its parts, which the descriptor sent then names
    entry_descriptor sent = d;
    sent.parts.clear();
    auto const upload = [&]() -> result<void> {
        if (s.part_size != 0 && d.size > s.part_size) return put_parts(file, tmp, sent);
        if (auto stored = put_cas(d.archive, file, content_type); !stored) return std::unexpected{stored.error()};
        return {};
    };
    if (s.directory.empty()) {
        using kind = state::kind;
        // the descriptor this command read or wrote: compared, nothing asked (cache.md 12.3)
        auto const known = [&](entry_descriptor const& there) {
            if (there.archive != d.archive) out.other = there;
            return out;
        };
        if (auto there = s.ac(key)) return known(*there);
        auto const sending = s.sending_lock("ac/" + key);
        if (auto there = s.ac(key)) return known(*there);  // pushed by another thread meanwhile
        if (s.given_up(kind::push)) return s.given_up_error(kind::push);
        // a server that ignores If-None-Match would replace it: asked first
        auto there = s.call("GET", "ac/" + key);
        if (!there) return s.broken(there.error().message, kind::push);
        if (there->status == 200) {
            s.succeeded(kind::push);
            auto other = read_descriptor(there->body, "ac/" + key + " of " + s.where());
            if (!other) return out;
            s.add_ac(key, *other);
            return known(*other);
        }
        if (there->status != 404) return s.broken("GET ac/" + key + ": " + http_status_text(there->status), kind::push);
        // the archive first, so that a reader never finds a descriptor naming nothing; not sent again when it is there
        if (auto ok = upload(); !ok) return std::unexpected{ok.error()};
        fs::path const text_file = tmp / (path_to_utf8(file.filename()) + ".ac");
        if (auto ok = write_file_atomic(text_file, descriptor_text(sent)); !ok) return std::unexpected{ok.error()};
        auto put = s.call("PUT", "ac/" + key, {"If-None-Match: *", "Content-Type: application/toml"}, text_file);
        std::error_code ec;
        fs::remove(long_path(text_file), ec);
        if (!put) return s.broken(put.error().message, kind::push);
        if (put->status == 412) {
            // pushed by another machine meanwhile
            s.succeeded(kind::push);
            auto again = s.call("GET", "ac/" + key);
            if (again && again->status == 200) compare(again->body);
            return out;
        }
        if (!written(put->status)) return s.broken("PUT ac/" + key + ": " + http_status_text(put->status), kind::push);
        s.succeeded(kind::push);
        s.add_ac(key, sent);
        out.added = true;
        return out;
    }

    fs::path const& base = s.directory;
    std::error_code ec;
    if (auto ok = upload(); !ok) return std::unexpected{ok.error()};
    fs::create_directories(long_path(base / "ac"), ec);
    if (ec) return fail(s.where() + ": cannot create ac/: " + ec.message());
    fs::path const descriptor = base / "ac" / key;
    fs::path const temporary = base / "tmp" / temporary_name();
    if (auto ok = write_file_atomic(temporary, descriptor_text(sent)); !ok) return fail(s.where() + ": " + ok.error().message);
    auto moved = move_file_if_absent(temporary, descriptor);
    if (!moved || !*moved) fs::remove(long_path(temporary), ec);
    if (!moved) return fail(s.where() + ": " + moved.error().message);
    out.added = *moved;
    if (!out.added) {
        if (auto text = read_file(descriptor)) compare(*text);
    }
    return out;
}

result<archive_written> write_entry_archive(fs::path const& entry, fs::path const& file)
{
    std::vector<std::string> names{std::begin(entry_archive_names), std::end(entry_archive_names)};
    return write_tree_archive(entry, names, file);
}

result<void> unpack_entry_archive(fs::path const& file, fs::path const& staging, std::string const& key)
{
    if (auto ok = extract_archive(file, staging, top_level::keep); !ok) return ok;
    std::error_code ec;
    auto const refuse = [&](std::string const& why) -> result<void> {
        fs::remove_all(long_path(staging), ec);
        return fail(why);
    };
    for (fs::directory_entry const& e : fs::directory_iterator{long_path(staging), ec}) {
        std::string const name = path_to_utf8(e.path().filename());
        if (std::ranges::find(entry_archive_names, name) == std::end(entry_archive_names)) return refuse("the archive holds '" + name + "', which no slice entry has");
    }
    auto text = read_file(staging / "key.txt");
    if (!text) return refuse("the archive has no key.txt");
    if (sha256_hex(*text) != key) return refuse("the key.txt of the archive is not that of the slice " + key);
    return {};
}

}
