// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "otok/core/error.hpp"
#include "otok/fetch/archive.hpp"
#include "otok/fetch/http.hpp"

// The stores of a build cache shared by the machines of an organization (cache.md 12, docs/PLAN.md decision 142):
// `cas/<sha256>`, the archives of slice entries, and `ac/<slice key>`, their descriptors.
namespace otok {

// The descriptor formats this otok reads and writes (cache.md 12.1): 1 names an archive in cas/, 2 an archive cut into parts.
inline constexpr std::int64_t descriptor_format = 1;
inline constexpr std::int64_t parted_descriptor_format = 2;

// ac/<slice key> (cache.md 12.1).
struct entry_descriptor
{
    std::string archive;        // the SHA-256 of the archive in cas/
    std::uint64_t size = 0;     // its size in bytes
    std::string pushed_by;      // the user name of the process that pushed it
    std::string machine;        // its host name
    std::string otok;           // its version
    std::string time;           // UTC, 2026-11-24T10:15:00Z
    std::vector<std::string> parts;  // the SHA-256 of each part in cas/, in order; empty: the archive is cas/<archive> itself
};

std::string descriptor_text(entry_descriptor const& d);

// A descriptor's text; an error for another `format` or a missing or wrong key. Unknown keys are ignored.
result<entry_descriptor> read_descriptor(std::string_view text, std::string const& where);

// A descriptor of an archive pushed now by this process: its user, its machine and this otok.
entry_descriptor describe_push(archive_written const& archive, std::string pushed_by);

// The name of this machine, for descriptors.
std::string host_name();

// The key of the descriptor of an input archive cut into parts (cache.md 12.6): the SHA-256 of "parts:<sha256>".
std::string parted_input_key(std::string const& sha256);

// What a push did (cache.md 12.3).
struct push_outcome
{
    bool added = false;                         // the descriptor is ours
    std::optional<entry_descriptor> other;      // a descriptor was there, naming another archive: not reproducible
};

class shared_store
{
public:
    // The store at `url` (config.md 2.3): `file:` for a directory, which must exist; `https` or `http` for a server (cache.md
    // 12.4), asked with `token` as a bearer token through `transport` (tests), else http_call with `settings`.
    // `part_size` (bytes, 0 for none) cuts what this store is given that is larger into parts (cache.md 12.6).
    static result<shared_store> open(std::string const& url, std::string token = {}, http_transport transport = {}, http_settings settings = {},
        std::uint64_t part_size = 0);

    std::string const& url() const noexcept;

    // ac/<key> (64 hex digits): nothing when the store has none. A directory store's descriptor is marked as used.
    result<std::optional<entry_descriptor>> lookup(std::string const& key) const;

    // cas/<archive> of `d`, or its parts joined, into `file` (written from scratch), checked against its SHA-256 and size; a part
    // missing is an error that leaves the store asked (cache.md 12.6).
    result<void> download(entry_descriptor const& d, std::filesystem::path const& file) const;

    // Uploads `archive` as cas/<d.archive>, or as parts when it is larger than the store's part size, then `d` as ac/<key>, each
    // only when absent (cache.md 12.3, 12.6).
    result<push_outcome> push(std::string const& key, std::filesystem::path const& archive, entry_descriptor const& d) const;

    // cas/<sha256>, or the parts its descriptor ac/<parted_input_key> names, into `file` (written from scratch), checked against
    // `sha256`: an input archive of the stores (cache.md 12.5, 12.6). False when the store does not have it, or is not asked
    // again in this command; an error, with nothing left at `file`, when it cannot be reached or gives other contents.
    result<bool> fetch_file(std::string const& sha256, std::filesystem::path const& file) const;

    // Uploads `file`, whose SHA-256 is `sha256`, as cas/<sha256> when the store does not have it (cache.md 12.5), or as parts
    // with a descriptor naming them pushed by `pushed_by` when it is larger than the store's part size (12.6). True when this
    // upload added it. Parts are written into `tmp` (the directory of `file` when empty).
    result<bool> put_file(std::string const& sha256, std::filesystem::path const& file, std::filesystem::path const& tmp = {},
        std::string const& pushed_by = {}) const;

private:
    struct state;
    explicit shared_store(std::shared_ptr<state const> s);
    result<bool> put_cas(std::string const& sha256, std::filesystem::path const& file, std::string const& content_type) const;
    result<void> put_parts(std::filesystem::path const& file, std::filesystem::path const& tmp, entry_descriptor& d) const;
    result<push_outcome> push_to(std::string const& key, std::filesystem::path const& file, entry_descriptor const& d, std::filesystem::path const& tmp,
        std::string const& content_type) const;
    std::shared_ptr<state const> state_;
};

// The names of a slice entry the archive holds (cache.md 12.1): not build.log.
inline constexpr std::string_view entry_archive_names[] = {"key.txt", "licenses", "prefix", "result.toml"};

// The archive of the slice entry `entry` (cache.md 12.1) in `file`.
result<archive_written> write_entry_archive(std::filesystem::path const& entry, std::filesystem::path const& file);

// Unpacks the archive of a slice entry into `staging`, which must not exist, and checks it: the names of
// entry_archive_names only, its key.txt hashing to `key` (cache.md 12.2). Nothing is left at `staging` on failure.
result<void> unpack_entry_archive(std::filesystem::path const& file, std::filesystem::path const& staging, std::string const& key);

}
