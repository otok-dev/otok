// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

// The builder (docs/PLAN.md decision 19) through `otok install` on a native project, with a fake
// toolchain: build.lua writes its "libraries" itself, so no compiler is needed.

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "otok/builder/builder.hpp"
#include "otok/builder/dev_tree.hpp"
#include "otok/commands/commands.hpp"
#include "otok/core/build_info.hpp"
#include "otok/core/fs.hpp"
#include "otok/core/sha256.hpp"
#include "otok/core/process.hpp"
#include "otok/core/sandbox.hpp"
#include "otok/fetch/git.hpp"
#include "otok/fetch/http.hpp"
#include "otok/index/index.hpp"
#include "otok/packager/packager.hpp"
#include "otok/target/linux/linux_target.hpp"
#include "otok/target/windows/windows_target.hpp"
#include "otok/version/constraint.hpp"
#include "test_util.hpp"

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#undef small  // rpcndr.h's, through aclapi.h
#else
#include <sys/stat.h>
#endif

using namespace otok;

// Every build of the test process (builder_test, host_target_test, commands_test) skips the check of the sandbox's exits,
// ~2 s each, one process at a time; sandbox_test tests the check itself. Set before main.
[[maybe_unused]] static bool const sandbox_exit_checks_skipped = (skip_sandbox_exit_checks(), true);

namespace {

target_info const* const native_targets[] = {&test::native_info()};

// A module of the fake pkg-config of the build machine (recipe-toml.md 3.3)
struct fake_module
{
    std::string version;
    std::vector<std::string> requires_public, requires_private, libs;
};

// The machine's pkg-config answering for `modules`, their .pc files written into `dir` (`Libs` with their libraries);
// counts its runs
pkg_config_runner fake_pkg_config(std::map<std::string, fake_module> modules, std::filesystem::path dir, int* runs = nullptr)
{
    for (auto const& [name, m] : modules) {
        std::string libs;
        for (std::string const& l : m.libs) libs += " -l" + l;
        std::ofstream{dir / (name + ".pc"), std::ios::binary} << "Name: " << name << "\nLibs: -L/usr/lib" << libs << "\nLibs.private: -lnot-linked\n";
    }
    return [modules, dir, runs](std::vector<std::string> const& a) -> result<pkg_config_output> {
        if (runs) ++*runs;
        std::string const& question = a.at(0);
        auto const it = modules.find(a.at(1));
        if (it == modules.end()) return pkg_config_output{1, ""};
        auto const lines = [](std::vector<std::string> const& names) {
            std::string out;
            for (std::string const& n : names) out += n + " >= 1\n";
            return pkg_config_output{0, out};
        };
        if (question == "--print-requires") return lines(it->second.requires_public);
        if (question == "--print-requires-private") return lines(it->second.requires_private);
        if (question == "--modversion") return pkg_config_output{0, it->second.version + "\n"};
        if (question == "--variable=pcfiledir") return pkg_config_output{0, path_to_utf8(dir) + "\n"};
        return fail("an unexpected question: " + question);
    };
}

// A second target of the same compiler, which builds no tools: a project of several target tables
target_info const& other_info()
{
    static target_info const other = [] {
        target_info t = test::native_info();
        t.name = "other";
        t.platforms.front().name = "other";
        t.host_system = "";
        t.tool_platform = "";
        return t;
    }();
    return other;
}

// `other` with two compilers of the machine's system and one ABI: a library whose recipe builds with `two` only is built there for
// a graph of `one` (docs/PLAN.md decision 91)
target_info const& abi_info()
{
    static target_info const abi = [] {
        target_info t = other_info();
        std::string const system = machine_environment("").system;
        t.environments = {{system, "", "one"}, {system, "", "two"}};
        t.any_host_compilers = {};
        t.abis = {{"one", "x"}, {"two", "x"}};
        return t;
    }();
    return abi;
}

std::string machine_arch()
{
    return test::native_info().platforms.front().architectures.front();
}

struct fake_toolchain
{
    std::string version = "1";
    bool reject = false;
    int profiles = 0;
    std::string tools;                          // tools_path
    env_vars env;                               // in the environment of the profiles
    std::vector<std::string> products;          // "<library>.<product>: <libraries>", as packaged
    std::set<std::string> bundled;              // the packages whose data files are to be bundled
    std::optional<std::set<std::string>> system;  // build_target::system_library; none: every library is the system's
    std::vector<std::string> problems;          // build_target::output_problems
    std::vector<std::string> unchecked;         // and its warnings: what it could not check
    std::vector<std::string> output_platforms;  // "<library>: <platforms>" of the packages output_problems is given
    std::vector<std::filesystem::path> read_paths;  // toolchain_profile::read_paths
    bool reproducible = true;                   // toolchain_profile::reproducible
    std::vector<std::string> own_programs;      // toolchain_profile::own_programs
    // the builds of otok publish run at once, each with targets of its own over this one toolchain
    std::mutex mutex;
};

class fake_target final : public build_target
{
public:
    explicit fake_target(fake_toolchain& t, target_info const& info = test::native_info(), std::set<std::string> lacking = {})
        : t_{t}, info_{info}, lacking_{std::move(lacking)}
    {
    }

    target_info const& info() const override { return info_; }
    std::string tool_arch() const override { return machine_arch(); }
    result<std::string> tools_path() override { return t_.tools; }

    // the compilers it is told it lacks
    result<void> find_compiler(build_environment const& e) override
    {
        if (lacking_.contains(e.compiler)) return fail("no " + e.compiler + " here");
        return {};
    }

    result<toolchain_profile> profile(slice_spec const& spec) override
    {
        std::lock_guard lock{t_.mutex};
        ++t_.profiles;
        toolchain_profile p;
        p.triple = "fake-triple";
        p.identity["fake"] = t_.version;
        p.description = "the fake toolchain " + t_.version;
        p.toolchain.env = t_.env;
        if (!p.toolchain.env.contains("PATH")) p.toolchain.env["PATH"] = "";
        p.toolchain.cflags = {"-fake"};
        // a slice of both configurations: the flags of each (build-lua-api.md 3.6)
        if (spec.both) p.toolchain.configurations = {{"release", {{"-O2"}, {"-O2"}, {}}}, {"debug", {{"-O0"}, {"-O0"}, {}}}};
        p.cmake_toolchain = "# the fake toolchain\n";
        p.read_paths = t_.read_paths;
        p.reproducible = t_.reproducible;
        p.own_programs = t_.own_programs;
        return p;
    }

    result<void> check_library(std::filesystem::path const&, slice_spec const&) override
    {
        if (t_.reject) return fail("not for this architecture");
        return {};
    }

    bool system_library(std::string const& loaded, slice_spec const&) const override { return !t_.system || t_.system->contains(loaded); }

    std::vector<std::string> output_problems(std::filesystem::path const&, std::span<output_package const> packages,
        std::map<std::string, std::string> const&, std::vector<std::string>& warnings) const override
    {
        std::lock_guard lock{t_.mutex};
        for (output_package const& p : packages) {
            std::string platforms;
            for (std::string const& platform : p.platforms) platforms += (platforms.empty() ? "" : " ") + platform;
            t_.output_platforms.push_back(p.library + ": " + platforms);
        }
        warnings.insert(warnings.end(), t_.unchecked.begin(), t_.unchecked.end());
        return t_.problems;
    }

    // the native output generator: it needs no toolchain
    result<void> make_package(built_package const& p, recipe const& rec, std::span<output_product const> products,
        std::filesystem::path const& staging) override
    {
        {
            std::lock_guard lock{t_.mutex};
            for (output_product const& o : products) {
                std::string text = p.library + "." + o.source->name + ":";
                for (library_ref const& l : o.libraries) text += " " + l.package + "/" + l.name;
                for (library_ref const& l : o.hidden_libraries) text += " (headers of " + l.package + "/" + l.name + ")";
                for (std::string const& d : o.defines) text += " [" + d + "]";
                t_.products.push_back(text);
            }
            if (p.bundle_data) t_.bundled.insert(p.library);
        }
        return native_->make_package(p, rec, products, staging);
    }

private:
    fake_toolchain& t_;
    target_info const& info_;
    std::set<std::string> lacking_;
    std::unique_ptr<build_target> native_ = target::linux::make_build_target({});  // its plain layout
};

// A build.lua that "builds" the library `name` and checks what it is given.
std::string build_lua(std::string const& name, std::string const& checks = "")
{
    return "function build(slice, options, deps)\n" + checks + "    otok.write(slice.prefix .. '/lib/lib" + name
        + ".a', '!<arch>\\n')\n    otok.write(slice.prefix .. '/include/" + name + ".h', 'int " + name + ";\\n')\n"
        + "    return { libraries = { " + name + " = slice.prefix .. '/lib/lib" + name + ".a' }, headers = slice.prefix .. '/include' }\nend\n";
}

class builder_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        for (std::string const library : {"a", "b", "gen", "ninja"}) {
            std::filesystem::path const file = upstream.path() / (library + "-1.0.tar.gz");
            test::write_tar_gz(file, {{library + "-1.0/" + library + ".c", "int " + library + ";\n"}, {library + "-1.0/LICENSE", "The license of " + library + ".\r\n"}});
            urls[library] = file_url(file);
            hashes[library] = sha256_file(file).value_or("?");
        }
        project.write("otok.toml", manifest);
        write_recipe("a", "1.0", build_lua("a", "    assert(otok.read(deps.b.include .. '/b.h') == 'int b;\\n')\n"),
            "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
        write_recipe("b", "2.0", build_lua("b"), options_of_b);
    }

    void write_recipe(std::string const& library, std::string const& version, std::string const& script, std::string const& extra = "",
        std::string const& source_extra = "")
    {
        std::string const dir = "recipes/" + library + "/";
        project.write(dir + "recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"" + library + "\"\nname = \"" + library + "\"\nversion = \"" + version
            + "\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\ndescription = \"Test.\"\n"
            + "[source]\nurl = \"" + urls[library] + "\"\nsha256 = \"" + hashes[library] + "\"\n" + source_extra
            + "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n"
            + "[[product]]\nname = \"P\"\nlibraries = [\"" + library + "\"]\n" + extra);
        project.write(dir + "build.lua", script);
    }

    int run(std::vector<std::string> const& args)
    {
        out.str({});
        err.str({});
        auto parsed = parse_command_line(args, global_options(), command_specs());
        if (!parsed) {
            err << parsed.error().message;
            return 2;
        }
        std::filesystem::path const cache_dir = cache.path();
        auto const extra = env;
        environment const environment = [cache_dir, extra](std::string_view name) -> std::optional<std::string> {
            if (name == "OTOK_CACHE_DIR") return path_to_utf8(cache_dir);
            if (auto it = extra.find(std::string{name}); it != extra.end()) return it->second;
#ifdef __linux__
            // no PATH, so no bwrap: unisolated, as asked, since otok refuses that unasked (docs/PLAN.md decision 103); the
            // tests of the sandbox give PATH
            if (name == "OTOK_SANDBOX" && !extra.contains("PATH")) return "0";
#endif
            return std::nullopt;
        };
        target_info const* const both_targets[] = {&test::native_info(), second};
        command_context ctx{project.path(), with_other ? std::span<target_info const* const>{both_targets} : native_targets, nullptr, out, err,
            environment};
        ctx.terminal = terminal;
        ctx.system_pkg_config = pkg_config ? pkg_config : [](std::vector<std::string> const&) -> result<pkg_config_output> {
            return fail("the build machine has no pkg-config");
        };
        ctx.os_release = os_release;
        ctx.tool_roots = tool_roots;
        ctx.nested = nested;
        ctx.http = http;
        ctx.make_build_targets = [this](machine_config const&) {
            std::vector<std::unique_ptr<build_target>> targets;
            targets.push_back(std::make_unique<fake_target>(toolchain));
            if (with_other && second_built) targets.push_back(std::make_unique<fake_target>(toolchain, *second, second_lacks));
            return targets;
        };
        // the toolchains' programs answer by name (docs/PLAN.md decision 38)
        ctx.probe_version = [this](std::filesystem::path const& program, std::vector<std::string> const&) -> result<std::string> {
            ++probes;
            auto const it = versions.find(path_to_utf8(program.stem()));
            if (it == versions.end()) return fail("not a fake program");
            return it->second;
        };
        return run_command(*parsed, ctx);
    }

    std::filesystem::path slices_of(std::string const& library, std::string const& version) const
    {
        return cache.path() / "builds" / library / (version + "-r1") / "slices";
    }

    std::size_t entries(std::filesystem::path const& dir) const
    {
        std::error_code ec;
        std::size_t n = 0;
        for (auto const& e : std::filesystem::directory_iterator{dir, ec}) n += e.is_directory() ? 1 : 0;
        return n;
    }

    std::string const options_of_b = "[options.level]\ntype = \"int\"\ndefault = 1\ndoc = \"d\"\n";
    std::string const manifest = "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n"
                                 "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n";

    test::temp_dir project;
    test::temp_dir cache;
    test::temp_dir upstream;
    std::map<std::string, std::string> urls, hashes, env;
    std::map<std::string, std::string> versions;  // fake program в†’ what its version command prints
    int probes = 0;
    // command_context::system_pkg_config, os_release: the machine's pkg-config and os-release (recipe-toml.md 3.3); none
    // by default, never the host's
    pkg_config_runner pkg_config;
    std::string os_release;
    bool tool_roots = false;                    // command_context::tool_roots: the project's [tool-deps] built as roots
    bool nested = false;                        // command_context::nested: an install of otok publish
    http_transport http;                        // command_context::http: the requests of the stores of the build cache
    bool with_other = false;                    // the target `other` besides `native` (other_info)
    target_info const* second = &other_info();  // that target
    bool second_built = true;                   // whether this machine has a build target for it
    std::set<std::string> second_lacks;         // the compilers that target does not find
    fake_toolchain toolchain;
    std::ostringstream out, err;
    terminal_caps terminal;                     // live: the display draws the slices under way
};

}

namespace {

// A target of every host that finds only the compilers it is told to.
class environment_target final : public build_target
{
public:
    explicit environment_target(std::set<std::string> compilers) : compilers_{std::move(compilers)} {}

    target_info const& info() const override { return target::windows::info(); }
    std::string tool_arch() const override { return machine_arch(); }
    result<toolchain_profile> profile(slice_spec const&) override { return fail("not built"); }
    result<void> make_package(built_package const&, recipe const&, std::span<output_product const>, std::filesystem::path const&) override
    {
        return {};
    }

    result<void> find_compiler(build_environment const& e) override
    {
        if (compilers_.contains(e.compiler)) return {};
        return fail("no " + e.compiler);
    }

private:
    std::set<std::string> compilers_;
};

std::vector<build_environment> environments_of(std::initializer_list<char const*> texts)
{
    std::vector<build_environment> envs;
    for (char const* text : texts) envs.push_back(*parse_environment(text));
    return envs;
}

}

TEST(machine_environment, is_the_first_the_machine_has)
{
    std::string const system = machine_environment("").system;
    std::string const other = system == "linux" ? "windows" : "linux";
    environment_target both{{"msvc", "clang-cl"}};
    auto e = machine_environment_of(both, environments_of({(other + "/clang-cl").c_str(), (system + "/msvc").c_str(), (system + "/clang-cl").c_str()}));
    ASSERT_TRUE(e.has_value()) << e.error().message;
    EXPECT_EQ(e->text(), system + "/msvc");  // the system's, without its architecture

    // with the machine's architecture, or another's
    std::string const arch = machine_environment("").arch;
    std::string const other_arch = arch == "arm64" ? "x86_64" : "arm64";
    e = machine_environment_of(both, environments_of({(system + "-" + other_arch + "/msvc").c_str(), (system + "-" + arch + "/clang-cl").c_str()}));
    ASSERT_TRUE(e.has_value()) << e.error().message;
    EXPECT_EQ(e->text(), system + "/clang-cl");

    // a compiler the machine has not is passed over, and named when none is left
    environment_target clang_cl{{"clang-cl"}};
    e = machine_environment_of(clang_cl, environments_of({(system + "/msvc").c_str(), (system + "/clang-cl").c_str()}));
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->compiler, "clang-cl");
    environment_target none{{}};
    e = machine_environment_of(none, environments_of({(system + "/msvc").c_str(), (other + "/clang-cl").c_str()}));
    ASSERT_FALSE(e.has_value());
    EXPECT_EQ(e.error().message, "this project builds 'windows' in " + system + "/msvc, " + other + "/clang-cl; this machine is "
        + std::string{host_machine()} + "; " + system + "/msvc: no msvc");

    // a target without environments: nothing to choose
    e = machine_environment_of(none, {});
    ASSERT_TRUE(e.has_value());
    EXPECT_TRUE(e->compiler.empty());
}

// What App Store review would reject in the output (build_target::output_problems, otok-toml.md 4.4, 4.5): warnings of
// otok install, errors of the installs of otok publish
TEST_F(builder_test, output_problems_warn_install_and_fail_publish)
{
    toolchain.problems = {"the library 'a' of 'a' uses required-reason APIs that no privacy manifest of its products declares: stat "
                          "(NSPrivacyAccessedAPICategoryFileTimestamp)"};
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the output 'Otok': the library 'a' of 'a' uses required-reason APIs that no privacy manifest of its "
        "products declares: stat (NSPrivacyAccessedAPICategoryFileTimestamp)\n"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("output 'Otok': "), std::string::npos) << out.str();
    // each package with the platforms it is built for, which the checks go by (docs/PLAN.md decision 135)
    EXPECT_EQ(toolchain.output_platforms, (std::vector<std::string>{"a: native", "b: native"}));

    // the install of otok publish
    nested = true;
    EXPECT_NE(run({"install"}), 0);
    EXPECT_NE(err.str().find("error: the output 'Otok': the library 'a' of 'a' uses required-reason APIs that no privacy manifest of its "
        "products declares: stat (NSPrivacyAccessedAPICategoryFileTimestamp)"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("warning: the output"), std::string::npos) << err.str();

    // a check it could not do stays a warning, of publish too
    toolchain.problems.clear();
    toolchain.unchecked = {"cannot read the exports of ICU (libicucore) in the SDK 'iphoneos': it is not a text stub in the YAML format (tbd version 4)"};
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the output 'Otok': cannot read the exports of ICU (libicucore) in the SDK 'iphoneos': it is not a text stub in "
        "the YAML format (tbd version 4)\n"), std::string::npos) << err.str();
}

// Several target tables: a package of each target, built with the dependencies of its own graph and put in the output of
// its target (docs/PLAN.md decision 82)
TEST_F(builder_test, builds_a_package_for_each_target)
{
    with_other = true;
    for (std::string const library : {"a", "b"}) {
        std::string text = read_file(project.path() / "recipes" / library / "recipe.toml").value_or("");
        auto const replace = [&text](std::string const& from, std::string const& to) { text.replace(text.find(from), from.size(), to); };
        replace("supported = [\"native\"]", "supported = [\"native\", \"other\"]");
        replace("description = \"Test.\"\n", "description = \"Test.\"\nvariant = \"all\"\n");
        project.write("recipes/" + library + "/recipe.toml", text);
    }
    project.write("otok.toml", manifest + "[other]\nplatforms = [\"other\"]\noutput = \"OtokOther\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 4 (0 from the cache)"), std::string::npos) << out.str();
    EXPECT_EQ(entries(slices_of("a", "1.0")), 2u);
    EXPECT_EQ(entries(slices_of("b", "2.0")), 2u);
    for (char const* output : {"Otok", "OtokOther"}) {
        for (char const* library : {"a", "b"}) EXPECT_TRUE(std::filesystem::exists(project.path() / output / library)) << output << "/" << library;
    }
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("library = \"a\"\ntarget = \"other\"\nbuild-on = [\"*/cc\"]\n"), std::string::npos) << lock;
    EXPECT_NE(lock.find("library = \"a\"\ntarget = \"native\"\nbuild-on = [\"*/cc\"]\n"), std::string::npos) << lock;

    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 4 (4 from the cache)"), std::string::npos) << out.str();
}

TEST(machine_environment, of_tool_slices)
{
    // the first environment of the target of the system, unless tool-build-on names another
    manifest m;
    EXPECT_EQ(m.tool_environment(target::linux::info()).text(), "linux/gcc");
    EXPECT_EQ(m.tool_environment(target::windows::info()).text(), "windows/msvc");
    EXPECT_EQ(m.tool_environment(test::native_info()).text(), machine_environment("").system + "/cc");
    m.tool_build_on = environments_of({"linux-arm64/clang"});
    EXPECT_EQ(m.tool_environment(target::linux::info()).text(), "linux/clang");  // without the architecture
    EXPECT_EQ(m.tool_environment(target::windows::info()).text(), "windows/msvc");
}

namespace {

// The fixture's recipes of a and b for `native` and `other`, with the environments `other_build_on` gives a library after
// `*/cc` in its `build-on`.
void for_both_targets(test::temp_dir& project, std::map<std::string, std::string> const& other_build_on = {})
{
    for (std::string const library : {"a", "b"}) {
        std::string text = read_file(project.path() / "recipes" / library / "recipe.toml").value_or("");
        auto const replace = [&text](std::string const& from, std::string const& to) { text.replace(text.find(from), from.size(), to); };
        replace("supported = [\"native\"]", "supported = [\"native\", \"other\"]");
        replace("description = \"Test.\"\n", "description = \"Test.\"\nvariant = \"all\"\n");
        if (auto it = other_build_on.find(library); it != other_build_on.end()) {
            replace("build-on = [\"*/cc\"]", "build-on = [\"*/cc\", \"" + it->second + "\"]");
        }
        project.write("recipes/" + library + "/recipe.toml", text);
    }
}

// A recipe for `other` only.
void only_for_other(test::temp_dir& project, std::string const& library)
{
    std::filesystem::path const file = project.path() / "recipes" / library / "recipe.toml";
    std::string text = read_file(file).value_or("");
    std::string const from = "supported = [\"native\"]";
    text.replace(text.find(from), from.size(), "supported = [\"other\"]");
    project.write("recipes/" + library + "/recipe.toml", text);
}

}

// docs/PLAN.md decision 100: the target tables this machine can build are built, the others skipped with a note each; the
// output of a skipped one is left as it is, and --locked checks the whole lock
TEST_F(builder_test, skips_a_target_this_machine_has_none_for)
{
    with_other = true;
    for_both_targets(project);
    write_recipe("gen", "1.0", build_lua("gen"));
    only_for_other(project, "gen");
    std::string const both = manifest + "[other]\nplatforms = [\"other\"]\noutput = \"OtokOther\"\n";
    std::string const gen = "[deps.gen]\nrecipe = { path = \"recipes/gen\" }\nplatforms = [\"other\"]\n";
    project.write("otok.toml", both + gen);

    // both built first: gen in OtokOther only
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "OtokOther" / "gen"));
    std::string const state = read_file(project.path() / "OtokOther" / ".otok-output.toml").value_or("?");

    // no target for `other` on this machine: native is built, OtokOther left with gen, which the project no longer has
    second_built = false;
    project.write("otok.toml", both);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("note: not building for 'other': this otok does not build it on this machine\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("output 'Otok': "), std::string::npos) << out.str();
    EXPECT_EQ(out.str().find("output 'OtokOther'"), std::string::npos) << out.str();
    EXPECT_EQ(err.str().find("error"), std::string::npos) << err.str();
    for (char const* library : {"a", "b", "gen"}) EXPECT_TRUE(std::filesystem::exists(project.path() / "OtokOther" / library)) << library;
    EXPECT_EQ(read_file(project.path() / "OtokOther" / ".otok-output.toml").value_or("?"), state);
    // the lock keeps both graphs
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("library = \"a\"\ntarget = \"other\"\n"), std::string::npos) << lock;
    EXPECT_NE(lock.find("library = \"a\"\ntarget = \"native\"\n"), std::string::npos) << lock;

    // the output of the target built is written anew
    std::filesystem::remove_all(project.path() / "Otok");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "a"));

    // --locked checks the graph of `other` too
    project.write("otok.toml", both + gen);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    write_recipe("gen", "1.1", build_lua("gen"));
    only_for_other(project, "gen");
    EXPECT_EQ(run({"install", "--locked"}), 1);
    EXPECT_NE(err.str().find("error: otok.lock is out of date (--locked):\n  gen@other: 1.0 (r1) -> 1.1 (r1)\n"), std::string::npos) << err.str();
}

// docs/PLAN.md decision 100: a target whose environments this machine lacks is skipped, the note naming them
TEST_F(builder_test, skips_a_target_without_its_environments)
{
    with_other = true;
    second_lacks = {"cc"};
    for_both_targets(project);
    project.write("otok.toml", manifest + "[other]\nplatforms = [\"other\"]\nbuild-on = [\"*/cc\"]\noutput = \"OtokOther\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const system = machine_environment("").system;
    EXPECT_NE(out.str().find("note: not building for 'other': this project builds 'other' in */cc; this machine is "
        + std::string{host_machine()} + "; " + system + "/cc: no cc here\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "a"));
    EXPECT_FALSE(std::filesystem::exists(project.path() / "OtokOther"));
}

// docs/PLAN.md decisions 91, 100: a library built in a substitute environment this machine lacks makes its target skipped
TEST_F(builder_test, skips_a_target_without_the_environment_of_a_library)
{
    with_other = true;
    second = &abi_info();
    second_lacks = {"two"};
    std::string const system = machine_environment("").system;
    for_both_targets(project, {{"a", system + "/one"}, {"b", system + "/two"}});
    project.write("otok.toml", manifest + "[other]\nplatforms = [\"other\"]\nbuild-on = [\"" + system + "/one\"]\noutput = \"OtokOther\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("note: not building for 'other': b@other is built in " + system + "/two (its recipe does not build in " + system
        + "/one), which this machine does not have: no two here\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "a"));
    EXPECT_FALSE(std::filesystem::exists(project.path() / "OtokOther"));

    // with that compiler, both are built
    second_lacks.clear();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(out.str().find("note:"), std::string::npos) << out.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "OtokOther" / "b"));
}

// docs/PLAN.md decision 100: a machine that can build none of the target tables is an error naming each, after the lock is
// written and the inputs fetched (otok-toml.md 4.9)
TEST_F(builder_test, builds_nothing_without_a_target_it_can_build)
{
    with_other = true;
    second_built = false;
    for_both_targets(project);
    std::string const system = machine_environment("").system;
    std::string const other = system == "linux" ? "windows" : "linux";
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nbuild-on = [\"" + other + "/cc\"]\n"
        "[other]\nplatforms = [\"other\"]\noutput = \"OtokOther\"\n"
        "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    ASSERT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("error: this machine can build none of the target tables of this project:\n"
        "  'native': this project builds 'native' in " + other + "/cc; this machine is " + std::string{host_machine()} + "\n"
        "  'other': this otok does not build it on this machine\n"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("otok.lock created:\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("inputs in the cache: 2 sources\n"), std::string::npos) << out.str();
    EXPECT_EQ(out.str().find("note:"), std::string::npos) << out.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "otok.lock"));
    EXPECT_FALSE(std::filesystem::exists(project.path() / "Otok"));

    // an environment of the machine among them: built
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nbuild-on = [\"" + other + "/cc\", \"" + system + "/cc\"]\n"
        "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

TEST_F(builder_test, builds_and_reuses_slices)
{
    std::string const slice = "native-" + machine_arch();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    std::string const e = err.str();
    EXPECT_NE(e.find("toolchain of 'native': the fake toolchain 1\n"), std::string::npos) << e;
    EXPECT_LT(e.find("building b 2.0 for " + slice), e.find("building a 1.0 for " + slice)) << e;  // dependencies first
    EXPECT_LT(e.find("built b 2.0 for " + slice + " ("), e.find("building a 1.0 for " + slice)) << e;  // after it is built

    ASSERT_EQ(entries(slices_of("b", "2.0")), 1u);
    std::filesystem::path entry;
    for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
        if (d.is_directory()) entry = d.path();  // not its lock file
    }
    EXPECT_EQ(entry.filename().string().size(), 32u);
    EXPECT_EQ(read_file(entry / "prefix" / "lib" / "libb.a").value_or("?"), "!<arch>\n");
    std::string const key = read_file(entry / "key.txt").value_or("?");
    EXPECT_NE(key.find("library = b\n"), std::string::npos) << key;
    EXPECT_NE(key.find("option.level = 1\n"), std::string::npos) << key;
    EXPECT_NE(key.find("slice = " + slice + "\n"), std::string::npos) << key;
    EXPECT_NE(key.find("toolchain.fake = 1\n"), std::string::npos) << key;
    EXPECT_EQ(sha256_hex(key).substr(0, 32), entry.filename().string());
    EXPECT_NE(read_file(entry / "result.toml").value_or("?").find("\"b\" = \"lib/libb.a\""), std::string::npos)
        << read_file(entry / "result.toml").value_or("?");
    EXPECT_TRUE(std::filesystem::exists(entry / "build.log"));

    // the same inputs: nothing is built
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();

    // another toolchain rebuilds everything; an option of b rebuilds b and a, which depends on it
    toolchain.version = "2";
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    project.write("otok.toml", manifest + "options = { level = 2 }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(entries(slices_of("b", "2.0")), 3u);
    EXPECT_EQ(entries(slices_of("a", "1.0")), 3u);

    // the toolchain was discovered for every slice it built; fetch builds nothing
    toolchain.profiles = 0;
    ASSERT_EQ(run({"fetch"}), 0) << err.str();
    EXPECT_EQ(toolchain.profiles, 0);
}

// cache.md 6.2: an entry whose result.toml is damaged (an older otok wrote '' for a program on Windows) is removed and
// built again, with a warning saying why; the slices depending on it are the cache's
TEST_F(builder_test, builds_a_damaged_slice_again)
{
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::filesystem::path entry;
    for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
        if (d.is_directory()) entry = d.path();
    }
    ASSERT_FALSE(entry.empty());
    std::string const good = read_file(entry / "result.toml").value_or("?");
    std::string const absolute = path_to_utf8((entry / "prefix" / "lib" / "libb.a").generic_u8string());
    std::pair<std::string, std::string> const damages[] = {
        {"\"b\" = \"\"", "libraries.b is empty"},
        {"\"b\" = \"" + absolute + "\"", "libraries.b '" + absolute + "' is not relative to prefix/"},
        {"\"b\" = \"../prefix/lib/libb.a\"", "libraries.b '../prefix/lib/libb.a' leaves prefix/"},
        {"\"b\" = \"lib/missing.a\"", "libraries.b 'lib/missing.a' is not a file"},
        {"\"b\" = \"lib\"", "libraries.b 'lib' is not a file"},
        {"\"b\" = 1", "libraries.b is not a string"},
    };
    for (auto const& [line, why] : damages) {
        std::string damaged = good;
        damaged.replace(damaged.find("\"b\" = \"lib/libb.a\""), std::string_view{"\"b\" = \"lib/libb.a\""}.size(), line);
        ASSERT_TRUE(write_file_atomic(entry / "result.toml", damaged));
        ASSERT_EQ(run({"install"}), 0) << why << "\n" << err.str();
        std::string const e = err.str();
        EXPECT_NE(e.find("warning: the cache entry '" + path_to_utf8(entry.generic_u8string()) + "' is damaged: " + why + "; building it again\n"),
            std::string::npos) << e;
        EXPECT_NE(out.str().find("slices: 2 (1 from the cache)\n"), std::string::npos) << why << "\n" << out.str();
        EXPECT_EQ(read_file(entry / "result.toml").value_or("?"), good) << why;
    }
    // a result.toml that is not TOML
    ASSERT_TRUE(write_file_atomic(entry / "result.toml", "[libraries\n"));
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the cache entry '" + path_to_utf8(entry.generic_u8string()) + "' is damaged: "), std::string::npos) << err.str();
    EXPECT_EQ(read_file(entry / "result.toml").value_or("?"), good);
    // a sound entry stays
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(err.str().find("damaged"), std::string::npos) << err.str();
}

// a symbolic link Windows refused: what the user can do (the text of ERROR_PRIVILEGE_NOT_HELD, as CMake writes it)
TEST_F(builder_test, a_refused_symbolic_link_gets_a_hint)
{
    write_recipe("b", "2.0", "function build(slice)\n    otok.log('CMake Error: file CREATE_LINK cannot symlink \"a\" to \"b\": A required privilege is not held by the client.')\n"
                             "    error('no luck')\nend\n", options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("hint: the build was refused a privilege, most likely that of making a symbolic link, which Windows grants with "
                             "Developer Mode on (Settings > System > For developers)"), std::string::npos) << err.str();

    write_recipe("b", "2.0", "function build(slice)\n    otok.log('step one')\n    error('no luck')\nend\n", options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_EQ(err.str().find("hint:"), std::string::npos) << err.str();
}

TEST_F(builder_test, reports_failures)
{
    std::string const slice = "native-" + machine_arch();
    write_recipe("b", "2.0", "function build(slice)\n    otok.log('step one')\n    error('no luck')\nend\n", options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    std::string const e = err.str();
    EXPECT_NE(e.find("error: b 2.0 for " + slice + ": b/build.lua:3: no luck"), std::string::npos) << e;
    // after the letters of the virtual drives on Windows (cache.md 7.1)
    std::size_t const tail = e.find("the end of the log:\n");
    ASSERT_NE(tail, std::string::npos) << e;
    EXPECT_NE(e.find("step one\n", tail), std::string::npos) << e;
    EXPECT_EQ(entries(slices_of("b", "2.0")), 0u);  // nothing half-built in the cache
    EXPECT_EQ(e.find("building a 1.0"), std::string::npos) << e;  // nothing starts after a failure

    // the whole work directory is kept, with the key it was built for (cache.md 7.1)
    EXPECT_NE(e.find("the work directory is kept in '"), std::string::npos) << e;
    std::filesystem::path const failed = cache.path() / "failed";
    auto const kept = [&] {
        std::vector<std::filesystem::path> dirs;
        for (auto const& d : std::filesystem::directory_iterator{failed}) dirs.push_back(d.path());
        std::ranges::sort(dirs);  // by the time in their names
        return dirs;
    };
    auto const whole = [](std::filesystem::path const& d) { return std::filesystem::exists(d / "source" / "b.c"); };
    ASSERT_EQ(kept().size(), 1u);
    std::filesystem::path const first = kept().front();
    EXPECT_EQ(first.filename().string().find("b-" + slice + "-"), 0u);
    EXPECT_NE(read_file(first / "build.log").value_or("?").find("step one\n"), std::string::npos);
    EXPECT_NE(read_file(first / "key.txt").value_or("?").find("library = b\n"), std::string::npos);
    EXPECT_TRUE(whole(first));

    // the next failure of the slice keeps its work directory, the earlier ones their logs and keys only (docs/PLAN.md
    // decision 185); a slice of another name keeps its own
    std::filesystem::create_directories(failed / ("b-" + slice + "-debug-20260101-000000") / "source");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_TRUE(std::filesystem::exists(failed / ("b-" + slice + "-debug-20260101-000000") / "source"));
    std::filesystem::remove_all(failed / ("b-" + slice + "-debug-20260101-000000"));
    ASSERT_EQ(kept().size(), 2u);
    EXPECT_FALSE(whole(kept()[0]));
    EXPECT_TRUE(std::filesystem::exists(kept()[0] / "build.log"));
    EXPECT_TRUE(std::filesystem::exists(kept()[0] / "key.txt"));
    EXPECT_FALSE(std::filesystem::exists(kept()[0] / "prefix"));
    EXPECT_TRUE(whole(kept()[1]));

    // every one, by config.toml or for one run
    env["OTOK_KEEP_BUILD_DIRS"] = "1";
    EXPECT_EQ(run({"install"}), 1);
    env.erase("OTOK_KEEP_BUILD_DIRS");
    EXPECT_EQ(run({"install", "--keep-build-dirs"}), 1);
    ASSERT_EQ(kept().size(), 4u);
    EXPECT_FALSE(whole(kept()[0]));
    for (std::size_t i = 1; i < 4; ++i) {
        EXPECT_EQ(kept()[i].filename().string().find("b-" + slice + "-"), 0u);
        EXPECT_TRUE(whole(kept()[i])) << kept()[i];
        EXPECT_TRUE(std::filesystem::exists(kept()[i] / "key.txt"));
    }
}

// docs/PLAN.md decision 59: -v, what slices build with and the commands they run; -vv, their output.
TEST_F(builder_test, shows_what_slices_build_with)
{
    std::string const child = path_to_utf8(path_from_utf8(OTOK_TEST_CHILD).generic_u8string());
    std::string const id = "[b/native-" + machine_arch() + "] ";
    write_recipe("b", "2.0", build_lua("b", "    otok.run({'" + child + "', 'args', 'from-the-child'})\n"), options_of_b);
    ASSERT_EQ(run({"install", "-v"}), 0) << err.str();
    std::string e = err.str();
    EXPECT_NE(e.find(id + "options: level = 1\n"), std::string::npos) << e;
    EXPECT_NE(e.find(id + "cflags: -fake"), std::string::npos) << e;
    EXPECT_NE(e.find(id + "work directory: "), std::string::npos) << e;
    EXPECT_NE(e.find(id + "slice key: "), std::string::npos) << e;
    EXPECT_NE(e.find(id + "$ " + child + " args from-the-child  (in source)\n"), std::string::npos) << e;
    EXPECT_EQ(e.find("\nfrom-the-child\n"), std::string::npos) << e;  // the output stays in the log

    // -vv: the output as it comes, the commands as the log has them
    project.write("otok.toml", manifest + "options = { level = 2 }\n");
    ASSERT_EQ(run({"install", "-vv"}), 0) << err.str();
    e = err.str();
    EXPECT_NE(e.find("\n$ " + child + " args from-the-child\nfrom-the-child\n"), std::string::npos) << e;
    EXPECT_EQ(e.find(id + "$ "), std::string::npos) << e;

    EXPECT_EQ(run({"install", "--progress=fancy"}), 1);
    EXPECT_EQ(err.str(), "error: --progress must be 'auto' or 'plain', not 'fancy'\n");
    EXPECT_EQ(run({"install", "--progress=plain"}), 0) << err.str();

    // on a terminal the slices under way are drawn below the lines, which say only when each is built
    terminal.live = true;
    project.write("otok.toml", manifest + "options = { level = 3 }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    e = err.str();
    EXPECT_EQ(e.find("building b 2.0"), std::string::npos) << e;
    EXPECT_NE(e.find("built b 2.0 for native-" + machine_arch() + " ("), std::string::npos) << e;
    project.write("otok.toml", manifest + "options = { level = 4 }\n");
    ASSERT_EQ(run({"install", "--progress=plain"}), 0) << err.str();
    EXPECT_NE(err.str().find("building b 2.0"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("\x1b["), std::string::npos) << err.str();
}

// install --format json: JSON lines, one event per line (cli-json.md 9)
TEST_F(builder_test, prints_json_lines)
{
    auto const events = [&] {
        std::vector<nlohmann::json> list;
        std::istringstream lines{out.str()};
        for (std::string line; std::getline(lines, line);) {
            auto j = nlohmann::json::parse(line, nullptr, false);
            EXPECT_FALSE(j.is_discarded()) << line;
            EXPECT_TRUE(j.is_object() && j.contains("event")) << line;
            list.push_back(std::move(j));
        }
        return list;
    };
    auto const names = [](std::vector<nlohmann::json> const& list) {
        std::string text;
        for (nlohmann::json const& e : list) text += e["event"].get<std::string>() + (e.contains("state") ? ":" + e["state"].get<std::string>() : "") + " ";
        return text;
    };
    std::string const slice = "native-" + machine_arch();

    ASSERT_EQ(run({"install", "--format", "json"}), 0) << err.str();
    auto list = events();
    EXPECT_EQ(names(list), "start lock:created inputs slice:building slice:built slice:building slice:built slices output end ");
    EXPECT_EQ(list.front(), nlohmann::json::parse(R"({"event": "start", "format": 1, "otok": ")" + std::string{build_info::version}
        + R"(", "command": "install"})"));
    EXPECT_EQ(list[1]["changes"], (nlohmann::json{"added a 1.0 (r1)", "added b 2.0 (r1)"}));
    EXPECT_EQ(list[2], nlohmann::json::parse(R"({"event": "inputs", "sources": 2, "resources": 0})"));
    nlohmann::json built = list[4];
    EXPECT_TRUE(built["seconds"].is_number()) << built;
    built.erase("seconds");
    EXPECT_EQ(built, nlohmann::json::parse(R"({"event": "slice", "state": "built", "library": "b", "id": "b", "version": "2.0", "revision": 1,
        "tool": false, "build-tools": false, "slice": ")" + slice + R"(", "configuration": "release", "dev": null, "from": null, "message": null, "log": null, "hint": null})"));
    EXPECT_EQ(list[7], nlohmann::json::parse(R"({"event": "slices", "count": 2, "cached": 0})"));
    EXPECT_EQ(list[8], nlohmann::json::parse(R"({"event": "output", "target": "native", "dir": "Otok", "copied": )"
        + std::to_string(list[8]["copied"].get<int>()) + R"(, "unchanged": 0, "removed": 0})"));
    EXPECT_EQ(list.back(), nlohmann::json::parse(R"({"event": "end", "exit": 0})"));
    // the progress for people stays on standard error
    EXPECT_NE(err.str().find("built b 2.0 for " + slice), std::string::npos) << err.str();

    // again: nothing changes
    ASSERT_EQ(run({"install", "--format", "json"}), 0) << err.str();
    list = events();
    EXPECT_EQ(names(list), "start lock:up-to-date inputs slice:cached slice:cached slices output end ");
    EXPECT_EQ(list[1]["changes"], nlohmann::json::array());
    ASSERT_EQ(run({"install", "--locked", "--format", "json"}), 0) << err.str();
    EXPECT_EQ(events()[1], nlohmann::json::parse(R"({"event": "lock", "state": "up-to-date", "changes": []})"));

    // a failed build: the slice failed, with its log and a hint, then its error as a diagnostic, before the end
    write_recipe("b", "2.0", "function build(slice)\n    otok.log('CMake Error: file CREATE_LINK cannot symlink \"a\" to \"b\": A required privilege is not held by the client.')\n"
        "    error('no luck')\nend\n", options_of_b + "[options.extra]\ntype = \"bool\"\ndefault = true\ndoc = \"d\"\n");
    EXPECT_EQ(run({"install", "--format", "json"}), 1);
    list = events();
    ASSERT_GE(list.size(), 3u);
    EXPECT_EQ(list.back(), nlohmann::json::parse(R"({"event": "end", "exit": 1})"));
    auto const failed_slice = std::ranges::find_if(list, [](nlohmann::json const& e) { return e["event"] == "slice" && e["state"] == "failed"; });
    ASSERT_NE(failed_slice, list.end()) << names(list);
    EXPECT_EQ((*failed_slice)["library"], "b");
    EXPECT_TRUE((*failed_slice)["seconds"].is_number()) << *failed_slice;
    EXPECT_NE((*failed_slice)["message"].get<std::string>().find("b/build.lua:3: no luck"), std::string::npos) << *failed_slice;
    EXPECT_EQ((*failed_slice)["hint"].get<std::string>().find("the build was refused a privilege, most likely that of making a symbolic link"), 0u)
        << *failed_slice;
    std::string const kept_log = (*failed_slice)["log"].get<std::string>();
    EXPECT_EQ(kept_log.find((cache.path() / "failed").generic_string()), 0u) << kept_log;
    EXPECT_TRUE(kept_log.ends_with("/build.log")) << kept_log;
    EXPECT_NE(read_file(std::filesystem::path{kept_log}).value_or("?").find("CREATE_LINK"), std::string::npos) << kept_log;
    nlohmann::json const& failure = list[list.size() - 2];
    EXPECT_EQ(failure["event"], "diagnostic");
    EXPECT_EQ(failure["severity"], "error");
    EXPECT_NE(failure["message"].get<std::string>().find("no luck"), std::string::npos) << failure;
    EXPECT_EQ(err.str().find("error:"), std::string::npos) << err.str();

    // an error before anything is built
    project.write("otok.toml", manifest + "[deps.zz]\nrecipe = { path = \"recipes/zz\" }\n");
    EXPECT_EQ(run({"install", "--format", "json"}), 1);
    EXPECT_EQ(names(events()), "start diagnostic end ");
}

// `otok log` (docs/PLAN.md decision 59): the newest log of a library's builds in the cache, a failed one too.
TEST_F(builder_test, shows_the_logs_of_builds)
{
    std::string const slice = "native-" + machine_arch();
    write_recipe("b", "2.0", "function build(slice)\n    otok.log('step one')\n    error('no luck')\nend\n", options_of_b);
    EXPECT_EQ(run({"log", "b"}), 1);
    EXPECT_NE(err.str().find("error: no log of 'b' in the cache '"), std::string::npos) << err.str();
    EXPECT_EQ(run({"install"}), 1);
    ASSERT_EQ(run({"log", "b"}), 0) << err.str();
    EXPECT_NE(err.str().find("the log of b 2.0 " + slice + " release, failed, "), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("step one\n"), std::string::npos) << out.str();

    write_recipe("b", "2.0", "function build(slice)\n    otok.log('step two')\n" + build_lua("b").substr(build_lua("b").find('\n') + 1),
        options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    ASSERT_EQ(run({"log", "b", slice}), 0) << err.str();
    EXPECT_NE(err.str().find("the log of b 2.0 " + slice + " release, "), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("failed"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("step two\n"), std::string::npos) << out.str();

    ASSERT_EQ(run({"log", "b", "--list"}), 0) << err.str();
    std::string const listed = out.str();
    EXPECT_LT(listed.find("2.0 " + slice + " release, "), listed.find("2.0 " + slice + " release, failed, ")) << listed;
    EXPECT_EQ(run({"log", "b", "other-slice"}), 1);
    EXPECT_NE(err.str().find("error: no log of 'b' for 'other-slice'"), std::string::npos) << err.str();

    // the list as JSON (cli-json.md 8)
    ASSERT_EQ(run({"log", "b", "--list", "--format", "json"}), 0) << err.str();
    EXPECT_EQ(err.str(), "");
    auto j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j["command"], "log");
    EXPECT_EQ(j["library"], "b");
    EXPECT_EQ(j["slice"], nullptr);
    EXPECT_TRUE(j["cache"].is_string());
    ASSERT_EQ(j["logs"].size(), 2u) << j;
    for (std::size_t i = 0; i < 2; ++i) {
        nlohmann::json const& l = j["logs"][i];
        EXPECT_EQ(l["version"], "2.0");
        EXPECT_EQ(l["slice"], slice);
        EXPECT_EQ(l["configuration"], "release");
        EXPECT_EQ(l["entry"], "build");
        EXPECT_EQ(l["failed"], i == 1);
        EXPECT_TRUE(std::filesystem::exists(path_from_utf8(l["file"].get<std::string>()))) << l;
        std::string const time = l["time"];
        EXPECT_EQ(time.size(), 20u) << time;  // 2026-11-22T12:30:33Z
        EXPECT_EQ(time.substr(10, 1) + time.substr(19), "TZ") << time;
    }
    EXPECT_EQ(run({"log", "b", "other-slice", "--list", "--format", "json"}), 1);
    j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j["logs"], nullptr);
    EXPECT_NE(j["diagnostics"][0]["message"].get<std::string>().find("no log of 'b' for 'other-slice'"), std::string::npos) << j;
    EXPECT_EQ(run({"log", "b", "--format", "json"}), 1);
    EXPECT_EQ(err.str(), "error: --format json needs --list: a log itself is text\n");
}

TEST_F(builder_test, checks_libraries)
{
    write_recipe("b", "2.0",
        "function build(slice)\n    otok.write(slice.prefix .. '/lib/libb.a', 'not an archive')\n"
        "    return { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix }\nend\n",
        options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the library 'b' ("), std::string::npos) << err.str();
    EXPECT_NE(err.str().find(") is not a static archive"), std::string::npos) << err.str();

    write_recipe("b", "2.0", build_lua("b"), options_of_b);
    toolchain.reject = true;
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the library 'b': not for this architecture"), std::string::npos) << err.str();
}

// recipe-toml.md 16: every library of a product whose `when` holds is returned
TEST_F(builder_test, checks_the_libraries_of_products)
{
    std::string const extra = "[options.extra]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n"
                              "[[product]]\nname = \"Extra\"\nlibraries = [\"extra\"]\nwhen = { option = \"extra\" }\n";
    write_recipe("b", "2.0", build_lua("b"), options_of_b + extra);
    ASSERT_EQ(run({"install"}), 0) << err.str();  // its condition does not hold
    project.write("otok.toml", manifest + "options = { extra = true }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned no library 'extra', which the product 'Extra' holds"), std::string::npos) << err.str();
}

TEST_F(builder_test, builds_every_configuration)
{
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\", \"release\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    std::string const b = R"(function build(slice)
    otok.write(slice.prefix .. '/lib/libb.a', '!<arch>\n' .. slice.configuration)
    otok.write(slice.prefix .. '/include/b.h', HEADER)
    return { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix .. '/include' }
end
)";
    auto const with_header = [&](std::string const& header) {
        std::string script = b;
        script.replace(script.find("HEADER"), 6, header);
        write_recipe("b", "2.0", script, options_of_b);
    };
    with_header("'int b;\\n'");
    // a debug slice links the debug slices of its dependencies (otok-toml.md 5)
    write_recipe("a", "1.0", build_lua("a", "    assert(otok.read(deps.b.libraries.b) == '!<arch>\\n' .. slice.configuration)\n"),
        "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building b 2.0 for native-" + machine_arch() + " (debug)\n"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("building b 2.0 for native-" + machine_arch() + "\n"), std::string::npos) << err.str();
    // the slices of a library counted as each is built (docs/PLAN.md decision 59)
    EXPECT_NE(err.str().find(" s), 1 of 2 slices\n"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find(" s), 2 of 2 slices\n"), std::string::npos) << err.str();
    EXPECT_EQ(entries(slices_of("b", "2.0")), 2u);
    std::filesystem::path const output = project.path() / "Otok" / "b";
    EXPECT_EQ(read_file(output / "lib" / "libb.a").value_or("?"), "!<arch>\nrelease");
    EXPECT_EQ(read_file(output / "debug" / "lib" / "libb.a").value_or("?"), "!<arch>\ndebug");
    EXPECT_EQ(read_file(output / "include" / "b.h").value_or("?"), "int b;\n");

    // one include/ for both: their headers must be the same
    with_header("'int b; /* ' .. slice.configuration .. ' */\\n'");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the header 'b.h' differs between the configurations"), std::string::npos) << err.str();
}

// A package of products of headers only is built from one slice, given as every slice of the package (recipe-toml.md
// 11.3): no platform, architecture, configuration, compiler or build_tools there, and a key without them.
TEST_F(builder_test, builds_one_slice_for_headers)
{
    auto const write_h = [&](std::string const& recipe_extra, std::string const& script) {
        project.write("recipes/h/recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"h\"\nname = \"h\"\nversion = \"1.0\"\nrevision = 1\nlicense = \"MIT\"\n"
            "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nlinkage = [\"static\", \"dynamic\"]\n" + recipe_extra
            + "[source]\nurl = \"" + urls["gen"] + "\"\nsha256 = \"" + hashes["gen"] + "\"\n"
            + "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n"
            + "[options.compiled]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n"
            + "[[product]]\nname = \"H\"\nlibraries = []\n"
            + "[[product]]\nname = \"HLib\"\nlibraries = [\"h\"]\nheaders = false\ndepends = [\"H\"]\nwhen = { option = \"compiled\" }\n");
        project.write("recipes/h/build.lua", script);
    };
    std::string const headers_script = R"(function build_tools(slice)
    error('build_tools runs before a headers slice')
end
function build(slice, options, deps)
    assert(slice.headers and slice.name == 'headers' and slice.os == 'native')
    assert(slice.platform == nil and slice.arch == nil and slice.configuration == nil and slice.linkage == nil)
    assert(slice.triple == nil and slice.compiler == nil and slice.tools == nil and slice.toolchain.cc == nil)
    assert(slice.toolchain.env.PATH ~= nil and slice.toolchain.env.CFLAGS == nil)
    local ok, message = pcall(otok.cmake, {})
    assert(not ok and message:find('otok.cmake: the headers slice has no compiler', 1, true), message)
    otok.write(slice.prefix .. '/include/h/h.h', 'int h;\n')
    return { libraries = {}, headers = slice.prefix .. '/include' }
end
)";
    write_h("", headers_script);
    // a compiled dependent reads its headers in each of its slices
    write_recipe("a", "1.0", build_lua("a", "    assert(otok.read(deps.h.include .. '/h/h.h') == 'int h;\\n')\n"),
        "[deps.h]\nversion = \">= 1\"\ndefault-recipe = \"p/h\"\n");
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\", \"release\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.h]\nrecipe = { path = \"recipes/h\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_NE(e.find("building h 1.0 for headers\n"), std::string::npos) << e;
    EXPECT_EQ(e.find("building h 1.0 for native"), std::string::npos) << e;
    // one slice of one: not counted
    std::size_t const built_h = e.find("built h 1.0 for headers (");
    ASSERT_NE(built_h, std::string::npos) << e;
    EXPECT_EQ(e.substr(built_h, e.find('\n', built_h) - built_h).find(" of "), std::string::npos) << e;
    EXPECT_NE(out.str().find("slices: 3 (0 from the cache)\n"), std::string::npos) << out.str();  // a's two and h's one
    ASSERT_EQ(entries(slices_of("h", "1.0")), 1u);
    std::string key;
    for (auto const& entry : std::filesystem::directory_iterator{slices_of("h", "1.0")}) {
        if (entry.is_directory()) key = read_file(entry.path() / "key.txt").value_or("");
    }
    EXPECT_NE(key.find("slice = headers\n"), std::string::npos) << key;
    EXPECT_NE(key.find("os = native\n"), std::string::npos) << key;
    for (std::string const absent : {"configuration", "linkage", "environment", "toolchain.fake", "deployment", "build-tools"}) {
        EXPECT_EQ(key.find("\n" + absent + " = "), std::string::npos) << absent << "\n" << key;
    }
    EXPECT_EQ(read_file(project.path() / "Otok" / "h" / "include" / "h" / "h.h").value_or("?"), "int h;\n");

    // shared by other configurations and linkages
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nlinkage = \"dynamic\"\n"
                               "[deps.h]\nrecipe = { path = \"recipes/h\" }\n");
    ASSERT_EQ(run({"update"}), 0) << err.str();
    EXPECT_NE(err.str().find("h 1.0 headers: cached"), std::string::npos) << err.str();
    EXPECT_EQ(entries(slices_of("h", "1.0")), 1u);

    // `headers-slice = false`: every slice
    write_h("headers-slice = false\n", R"(function build(slice)
    assert(not slice.headers and slice.arch ~= nil)
    otok.write(slice.prefix .. '/include/h/h.h', 'int h;\n')
    return { libraries = {}, headers = slice.prefix .. '/include' }
end
)");
    ASSERT_EQ(run({"update"}), 0) << err.str();
    EXPECT_NE(err.str().find("building h 1.0 for native-" + machine_arch() + "\n"), std::string::npos) << err.str();

    // a product holding libraries: every slice; with `headers-slice = true`, an error
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n"
                               "[deps.h]\nrecipe = { path = \"recipes/h\" }\noptions = { compiled = true }\n");
    write_h("headers-slice = true\n", headers_script);
    EXPECT_EQ(run({"update"}), 1);
    EXPECT_NE(err.str().find("h: 'headers-slice' in its recipe is true, but its product 'HLib' holds libraries on 'native' (recipe-toml.md 11.3)"),
        std::string::npos) << err.str();
}

// recipe-toml.md 3.2: a tree in the directory of its group, built for trees alone, and returned by recipes of trees alone
TEST_F(builder_test, builds_trees)
{
    std::string const tree = "[recipe]\napi = 1\nlibrary = \"b\"\nname = \"b\"\nversion = \"2.0\"\nrevision = 1\nlicense = \"MIT\"\n"
                             "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nconsumer = \"tree\"\n[source]\nurl = \""
        + urls["b"] + "\"\nsha256 = \"" + hashes["b"] + "\"\n[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n" + options_of_b;
    project.write("recipes/b/recipe.toml", tree);
    // with a pkg-config file naming the prefix, made relative before the tree's text files are checked (decision 72)
    std::string const script = "function build(slice)\n    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n"
                               "    otok.write(slice.prefix .. '/lib/pkgconfig/b.pc', 'prefix=' .. slice.prefix .. '\\nincludedir=' .. slice.prefix .. '/include\\n')\n"
                               "    return { tree = slice.prefix }\nend\n";
    project.write("recipes/b/build.lua", script);
    // a library of products over it, refused before anything is built
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("a depends on b, whose recipe gives its tree (consumer = \"tree\"); only recipes of trees depend on trees (recipe-toml.md 3.2)"),
        std::string::npos) << err.str();

    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::filesystem::path const output = project.path() / "Otok";
    EXPECT_EQ(read_file(output / "b" / machine_arch() / "include" / "b.h").value_or("?"), "int b;\n");
    EXPECT_TRUE(std::filesystem::exists(output / "b" / "licenses" / "b" / "LICENSE"));
    EXPECT_NE(read_file(output / ".otok-output.toml").value_or("").find(" tree b\""), std::string::npos);
    EXPECT_EQ(read_file(output / "b" / machine_arch() / "lib" / "pkgconfig" / "b.pc").value_or("?"),
        "prefix=${pcfiledir}/../..\nincludedir=${prefix}/include\n");

    // a tree recipe returning no tree, and one of products returning one
    project.write("recipes/b/build.lua", "function build(slice)\n    return { programs = {} }\nend\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned no 'tree', which a recipe of a tree returns (build-lua-api.md 8)"), std::string::npos) << err.str();
    write_recipe("b", "2.0", script, options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned 'tree', but its recipe has no consumer = \"tree\" (recipe-toml.md 3.2)"), std::string::npos) << err.str();
}

// build-lua-api.md 3.6, cache-key.md 3.3: a tree of both configurations in one slice on a target that builds it so, with
// the slices of both configurations of its dependencies, given as the slice of each and packaged as one tree
TEST_F(builder_test, builds_both_configurations_of_a_tree_in_one_slice)
{
    write_recipe("a", "1.0", build_lua("a"));
    project.write("recipes/b/recipe.toml", "[recipe]\napi = 1\nlibrary = \"b\"\nname = \"b\"\nversion = \"2.0\"\nrevision = 1\nlicense = \"MIT\"\n"
                                           "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nconsumer = \"tree\"\n[source]\nurl = \""
            + urls["b"] + "\"\nsha256 = \"" + hashes["b"] + "\"\n[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n"
            + "[deps.a]\nversion = \">= 1\"\ndefault-recipe = \"p/a\"\n" + options_of_b);
    project.write("recipes/b/build.lua", R"(function build(slice, options, deps)
    assert(slice.configuration == nil, "a configuration")
    assert(#slice.configurations == 2 and slice.configurations[1] == "release" and slice.configurations[2] == "debug")
    assert(slice.toolchain.configurations.debug.cflags[1] == "-O0" and slice.toolchain.configurations.release.cflags[1] == "-O2")
    assert(deps.a.configurations.debug.prefix ~= deps.a.configurations.release.prefix)
    assert(deps.a.configurations.release.prefix == deps.a.prefix)
    otok.write(slice.prefix .. '/include/b.h', 'int b;\n')
    return { tree = slice.prefix }
end
)");
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\", \"release\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_NE(e.find("building b 2.0 for native-" + machine_arch() + " (debug and release)\n"), std::string::npos) << e;
    EXPECT_EQ(e.find("building b 2.0 for native-" + machine_arch() + " (debug)\n"), std::string::npos) << e;
    EXPECT_NE(out.str().find("slices: 3 (0 from the cache)\n"), std::string::npos) << out.str();  // a's two and b's one
    ASSERT_EQ(entries(slices_of("b", "2.0")), 1u);
    EXPECT_EQ(entries(slices_of("a", "1.0")), 2u);
    std::string key;
    for (auto const& entry : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
        if (entry.is_directory()) key = read_file(entry.path() / "key.txt").value_or("");
    }
    EXPECT_NE(key.find("configuration = debug,release\n"), std::string::npos) << key;
    EXPECT_NE(key.find("dep.a.debug = "), std::string::npos) << key;
    EXPECT_NE(key.find("dep.a.release = "), std::string::npos) << key;
    std::filesystem::path const output = project.path() / "Otok";
    EXPECT_EQ(read_file(output / "b" / machine_arch() / "include" / "b.h").value_or("?"), "int b;\n");
    EXPECT_FALSE(std::filesystem::exists(output / "b" / (machine_arch() + "-debug")));

    // one configuration: an ordinary slice
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    EXPECT_EQ(run({"update"}), 1);  // its script asks for both
    EXPECT_NE(err.str().find("a configuration"), std::string::npos) << err.str();
}

// The project's C and C++ standards (otok-toml.md 5.1): in the slice, after otok's flags, and in the slice key.
TEST_F(builder_test, passes_the_standards)
{
    // in the target table: one standard for every library of the target (otok-toml.md 5.1)
    auto const with = [&](std::string const& standard) {
        std::string text = manifest;
        text.replace(text.find("[deps.a]"), 0, "c-standard = 99\ncxx-standard = " + standard + "\n");
        project.write("otok.toml", text);
    };
    std::string const checks = "    local flag = '-std=gnu++' .. slice.cxx_standard\n"
                               "    assert(slice.toolchain.cxxflags[#slice.toolchain.cxxflags] == flag)\n"
                               "    assert(slice.toolchain.env.CXXFLAGS:find(flag, 1, true))\n"
                               "    assert(slice.c_standard == 99)\n"
                               "    assert(slice.toolchain.cflags[#slice.toolchain.cflags] == '-std=gnu99')\n"
                               "    assert(slice.toolchain.env.CFLAGS:find('-std=gnu99', 1, true))\n"
                               // CMake gives the flags from its variables, none of otok's in its *_INIT (docs/PLAN.md decision 179)
                               "    local tc = otok.read(otok.cmake_toolchain())\n"
                               "    assert(tc:find('set(CMAKE_C_STANDARD 99 CACHE', 1, true))\n"
                               "    assert(tc:find('set(CMAKE_CXX_STANDARD ' .. slice.cxx_standard .. ' CACHE', 1, true))\n"
                               "    assert(tc:find('set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE', 1, true))\n"
                               "    assert(tc:find('set(CMAKE_C_EXTENSIONS ON CACHE', 1, true))\n"
                               "    assert(tc:find('set(CMAKE_POLICY_DEFAULT_CMP0067 NEW CACHE', 1, true))\n"
                               "    for _, lang in ipairs({ 'C', 'CXX', 'OBJC', 'OBJCXX', 'ASM' }) do\n"
                               "        local init = tc:match('CMAKE_' .. lang .. '_FLAGS_INIT \"([^\"]*)\"')\n"
                               "        assert(init and not init:find('-std=', 1, true) and not init:find('/std:', 1, true), lang)\n"
                               "    end\n";
    write_recipe("b", "2.0", build_lua("b", checks), options_of_b);
    write_recipe("a", "1.0", build_lua("a", checks), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    with("23");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();

    // another standard: other slices
    with("20");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    with("23");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();

    // a tool: not the target's, the lowest its recipe allows (docs/PLAN.md decision 116), or its own in [tool-deps]
    project.write("recipes/gen/recipe.toml",
        "[recipe]\napi = 1\nlibrary = \"gen\"\nname = \"gen\"\nversion = \"1.0\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\n"
        "description = \"Test.\"\ncxx-standard = \">= 17\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
        "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"gen\"]\n");
    auto const gen_expects = [&](int standard) {
        project.write("recipes/gen/build.lua", "function build(slice)\n    assert(slice.cxx_standard == " + std::to_string(standard)
            + ", slice.cxx_standard)\n    otok.write(slice.prefix .. '/bin/gen', 'gen')\n    return { programs = { gen = slice.prefix .. '/bin/gen' } }\nend\n");
    };
    write_recipe("a", "1.0", build_lua("a", checks), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n"
        "[toolchains]\ngen = { default-recipe = \"p/gen\" }\n");
    gen_expects(17);
    with("23");
    project.write("otok.toml", read_file(project.path() / "otok.toml").value_or("?") + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    gen_expects(20);
    project.write("otok.toml", read_file(project.path() / "otok.toml").value_or("?") + "cxx-standard = 20\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

TEST_F(builder_test, python_of_builds_has_none_of_the_users_modules)
{
    // as an environment captured from the user's brings them (docs/PLAN.md decision 71)
    toolchain.env = {{"PYTHONPATH", "/u/modules"}, {"PYTHONHOME", "/u/python"}, {"PYTHONNOUSERSITE", "0"}};
    std::string const checks = "    assert(slice.toolchain.env.PYTHONPATH == nil)\n"
                               "    assert(slice.toolchain.env.PYTHONHOME == nil)\n"
                               "    assert(slice.toolchain.env.PYTHONNOUSERSITE == '1')\n";
    write_recipe("b", "2.0", build_lua("b", checks), options_of_b);
    write_recipe("a", "1.0", build_lua("a", checks), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
#ifdef _WIN32
    // names are case-insensitive there
    toolchain.env = {{"PythonPath", "/u/modules"}};
    write_recipe("b", "2.0", build_lua("b", checks + "    assert(slice.toolchain.env.PythonPath == nil)\n"), options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
#endif
}

TEST_F(builder_test, relocates_pkg_config_files)
{
    // the prefix of the build becomes the place of the file (docs/PLAN.md decision 72); a longer name beside it stays,
    // as do line endings; b writes what its dependent must read
    write_recipe("b", "2.0", build_lua("b", R"(    local p = slice.prefix
    otok.write(p .. '/lib/pkgconfig/b.pc', 'prefix=' .. p .. '\nlibdir=' .. p .. '/lib\nincludedir=${prefix}/include\nother=' .. p
        .. '-x/y\nLibs: -L' .. p .. '/lib -lb\n')
    otok.write(p .. '/share/pkgconfig/c.pc', 'Cflags: -I' .. p .. '/include\r\nName: c')
    otok.write(p .. '/share/expected-b.pc', 'prefix=${pcfiledir}/../..\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\nother=' .. p
        .. '-x/y\nLibs: -L${prefix}/lib -lb\n')
)"), options_of_b);
    write_recipe("a", "1.0", build_lua("a", R"(    local b = deps.b.prefix
    assert(otok.read(b .. '/lib/pkgconfig/b.pc') == otok.read(b .. '/share/expected-b.pc'), otok.read(b .. '/lib/pkgconfig/b.pc'))
    assert(otok.read(b .. '/share/pkgconfig/c.pc') == 'Cflags: -I${pcfiledir}/../../include\r\nName: c', otok.read(b .. '/share/pkgconfig/c.pc'))
)"), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

TEST_F(builder_test, checks_libraries_by_linkage)
{
    project.write("otok.toml", manifest + "linkage = \"dynamic\"\n");
    auto const b_builds = [&](std::string const& library) {
        write_recipe("b", "2.0", R"(function build(slice)
    assert(slice.linkage == 'dynamic')
    local elf = '\127ELF\2\1' .. string.rep('\0', 10) .. '\3\0'
    local dll = 'MZ' .. string.rep('\0', 58) .. '\128\0\0\0' .. string.rep('\0', 64) .. 'PE\0\0' .. string.rep('\0', 18) .. '\34\32' .. string.rep('\0', 64)
    otok.write(slice.prefix .. '/include/b.h', 'int b;\n')
)" + library + R"(
end
)", options_of_b);
        std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("");
        text.replace(text.find("description = "), 0, "linkage = [\"static\", \"dynamic\"]\n");
        project.write("recipes/b/recipe.toml", text);
    };
    // a shared object; its dependent is told how it was built (build-lua-api.md 4)
    b_builds("    otok.write(slice.prefix .. '/lib/libb.so', elf)\n    return { libraries = { b = slice.prefix .. '/lib/libb.so' }, headers = slice.prefix .. '/include' }");
    write_recipe("a", "1.0", build_lua("a", "    assert(deps.b.linkage == 'dynamic')\n"), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "b" / "lib" / "libb.so"));

    // a RUNPATH into the build (docs/PLAN.md decision 31); a path in other bytes is no matter
    b_builds("    otok.write(slice.prefix .. '/lib/libb.so', elf .. slice.prefix)\n    return { libraries = { b = slice.prefix .. '/lib/libb.so' }, headers = slice.prefix .. '/include' }");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    b_builds("    otok.write(slice.prefix .. '/lib/libb.so', " + test::lua_bytes(test::elf_image(29)) + " .. slice.prefix .. '/lib\\0')\n"
             "    return { libraries = { b = slice.prefix .. '/lib/libb.so' }, headers = slice.prefix .. '/include' }");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("/lib' (an install name, RPATH or NEEDED entry), which leads into otok's directories: the consumer's executable must choose "
                             "where libraries are"),
        std::string::npos)
        << err.str();

    // a DLL linked against directly, and one with its import library
    b_builds("    otok.write(slice.prefix .. '/bin/b.dll', dll)\n    return { libraries = { b = slice.prefix .. '/bin/b.dll' }, headers = slice.prefix .. '/include' }");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find(") is a DLL: return its import library as link and the DLL as runtime"), std::string::npos) << err.str();
    b_builds("    otok.write(slice.prefix .. '/bin/b.dll', dll)\n    otok.write(slice.prefix .. '/lib/b.lib', '!<arch>\\n')\n"
             "    return { libraries = { b = { link = slice.prefix .. '/lib/b.lib', runtime = slice.prefix .. '/bin/b.dll' } }, headers = slice.prefix .. '/include' }");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "b" / "bin" / "b.dll"));
    EXPECT_TRUE(std::filesystem::exists(project.path() / "Otok" / "b" / "lib" / "b.lib"));

    // built static, it must be a static archive
    project.write("otok.toml", manifest);
    write_recipe("a", "1.0", build_lua("a"), "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    write_recipe("b", "2.0", "function build(slice)\n    otok.write(slice.prefix .. '/lib/libb.so', '\\127ELF\\2\\1' .. string.rep('\\0', 10) .. '\\3\\0')\n"
                             "    return { libraries = { b = slice.prefix .. '/lib/libb.so' }, headers = slice.prefix }\nend\n", options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("/lib/libb.so) is not a static archive"), std::string::npos) << err.str();
}

// What a dynamic library loads (build-lua-api.md 8, docs/PLAN.md decision 80): its slice's, a dependency's, direct or not, a
// library of its products' `link` or the system's, as the target tells; nothing else of the machine.
TEST_F(builder_test, checks_what_libraries_load)
{
    toolchain.system = std::set<std::string>{"libc.so.6"};
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.a]\nrecipe = { path = \"recipes/a\" }\n"
                               "linkage = \"dynamic\"\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n[deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    // a needs b, which needs gen, whose library directory has a shared object
    write_recipe("gen", "1.0", build_lua("gen", "    otok.write(slice.prefix .. '/lib/libgen.so.3', 'gen')\n"));
    write_recipe("b", "2.0", build_lua("b"), options_of_b + "[deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n");
    auto const a_loads = [&](std::string const& loaded, std::string const& product = "") {
        write_recipe("a", "1.0",
            "function build(slice)\n    otok.write(slice.prefix .. '/include/a.h', 'int a;\\n')\n"
            "    otok.write(slice.prefix .. '/lib/liba.so', " + test::lua_bytes(test::elf_image(1) + loaded + '\0') + ")\n"
            "    return { libraries = { a = slice.prefix .. '/lib/liba.so' }, headers = slice.prefix .. '/include' }\nend\n",
            product + "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
        std::string text = read_file(project.path() / "recipes" / "a" / "recipe.toml").value_or("");
        text.replace(text.find("description = "), 0, "linkage = [\"static\", \"dynamic\"]\n");
        project.write("recipes/a/recipe.toml", text);
    };
    std::string const refused = "/lib/liba.so) loads '";
    std::string const why = "', which is neither its slice's, nor a dependency's, nor the system's: a library of the build machine, or of a "
                            "dependency the recipe does not declare; an interface of the system taken from the machine as it is (crypt, pam) "
                            "is named in 'link' of a product or in [tool] link (recipe-toml.md 3.1, 11)";

    a_loads("libc.so.6");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    a_loads("libgen.so.3");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    a_loads("libfontconfig.so.1", "link = { libraries = [\"fontconfig\"] }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    // a library of the machine
    a_loads("libpng16.so.16");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find(refused + "libpng16.so.16" + why), std::string::npos) << err.str();
    // a dependency's name, but by a path the build machine has
    a_loads("/opt/homebrew/lib/libgen.so.3");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find(refused + "/opt/homebrew/lib/libgen.so.3" + why), std::string::npos) << err.str();
}

// What the binaries of a tree load (build-lua-api.md 8): its own, or a library of `[tree] link` (recipe-toml.md 3.2)
TEST_F(builder_test, checks_what_trees_load)
{
    toolchain.system = std::set<std::string>{"libc.so.6"};
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    auto const b_loads = [&](std::string const& loaded, std::string const& tree_table = "") {
        project.write("recipes/b/recipe.toml", "[recipe]\napi = 1\nlibrary = \"b\"\nname = \"b\"\nversion = \"2.0\"\nrevision = 1\nlicense = \"MIT\"\n"
                                               "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nconsumer = \"tree\"\n[source]\nurl = \""
                + urls["b"] + "\"\nsha256 = \"" + hashes["b"] + "\"\n[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n" + options_of_b + tree_table);
        project.write("recipes/b/build.lua", "function build(slice)\n    otok.write(slice.prefix .. '/lib/libown.so.1', 'own')\n"
            "    otok.write(slice.prefix .. '/plugins/platforms/libqxcb.so', " + test::lua_bytes(test::elf_image(1) + loaded + '\0') + ")\n"
            "    return { tree = slice.prefix }\nend\n");
    };
    b_loads("libown.so.1");  // a file of its own tree
    ASSERT_EQ(run({"install"}), 0) << err.str();
    b_loads("libxcb.so.1");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("'plugins/platforms/libqxcb.so' of the tree (" ), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("loads 'libxcb.so.1', which is neither its slice's, nor a dependency's, nor the system's: a library of the build machine, or "
                             "of a dependency the recipe does not declare; an interface of the system taken from the machine as it is (xcb, fontconfig, "
                             "GL) is named in [tree] link (recipe-toml.md 3.2)"),
        std::string::npos) << err.str();
    b_loads("libxcb.so.1", "[tree]\nlink = { libraries = [\"xcb\"] }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    // a tree built against another loads the libraries of that one's tree, as Qt SVG loads qtbase's libQt6Gui
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n"
                               "[deps.e]\nrecipe = { path = \"recipes/e\" }\n");
    project.write("recipes/e/recipe.toml", "[recipe]\napi = 1\nlibrary = \"e\"\nname = \"e\"\nversion = \"1.0\"\nrevision = 1\nlicense = \"MIT\"\n"
                                           "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nconsumer = \"tree\"\ntree-group = \"b\"\n[source]\nurl = \""
        + urls["b"] + "\"\nsha256 = \"" + hashes["b"] + "\"\n[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"x/b\"\n");
    project.write("recipes/e/build.lua", "function build(slice)\n    otok.write(slice.prefix .. '/lib/libext.so.1', "
        + test::lua_bytes(test::elf_image(1) + std::string{"libown.so.1"} + '\0') + ")\n    return { tree = slice.prefix }\nend\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

// recipe-toml.md 3.3: the modules of [system] asked before the build, the missing ones named with the packages of the
// machine's distribution, their copies the only modules of the machine pkg-config finds, their versions in the key, the
// libraries they link loaded
TEST_F(builder_test, takes_the_modules_of_the_system)
{
    toolchain.system = std::set<std::string>{"libc.so.6"};
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    project.write("recipes/b/recipe.toml", "[recipe]\napi = 1\nlibrary = \"b\"\nname = \"b\"\nversion = \"2.0\"\nrevision = 1\nlicense = \"MIT\"\n"
                                           "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\nconsumer = \"tree\"\n[source]\nurl = \""
        + urls["b"] + "\"\nsha256 = \"" + hashes["b"] + "\"\n[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n" + options_of_b
        + "[system]\npkg-config = [\"xa\", { module = \"xoff\", when = { option = \"level\", is = 7 } }]\n"
          "packages = { debian = [\"libxa-dev\", \"libxb-dev\"], fedora = [\"xa-devel\"] }\n");
    project.write("recipes/b/build.lua",
        "function build(slice)\n"
        "    local dir = slice.toolchain.env.PKG_CONFIG_LIBDIR\n"
        "    assert(otok.exists(dir .. '/xa.pc') and otok.exists(dir .. '/xb.pc'), 'no copies in ' .. tostring(dir))\n"
        "    otok.write(slice.prefix .. '/plugins/libplugin.so', " + test::lua_bytes(test::elf_image(1) + std::string{"libxa.so.1"} + '\0') + ")\n"
        "    return { tree = slice.prefix }\nend\n");

    // no pkg-config on the machine
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the build machine has no pkg-config; the modules of [system] are asked of the machine's pkg-config (recipe-toml.md 3.3): "
                             "install pkg-config (or pkgconf) and the packages that give them"),
        std::string::npos) << err.str();

    // xa missing, on a machine of a distribution like Debian
    test::temp_dir system;
    pkg_config = fake_pkg_config({{"xb", {"2.0", {}, {}, {"xb"}}}}, system.path());
    os_release = "ID=ubuntu\nID_LIKE=debian\n";
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the build machine lacks the pkg-config modules xa of [system] (recipe-toml.md 3.3); on ubuntu (debian): libxa-dev libxb-dev"),
        std::string::npos) << err.str();
    os_release = "ID=gentoo\n";
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("lacks the pkg-config modules xa of [system] (recipe-toml.md 3.3); the recipe names their packages for debian, fedora"),
        std::string::npos) << err.str();

    // there: xa, and xb it requires, the only modules of its pkg-config; their versions in the key; libxa loaded
    pkg_config = fake_pkg_config({{"xa", {"1.2", {"xb"}, {}, {"xa"}}}, {"xb", {"2.0", {}, {}, {"xb"}}}}, system.path());
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string keys;
    for (auto const& entry : std::filesystem::recursive_directory_iterator{slices_of("b", "2.0")}) {
        if (entry.path().filename() == "key.txt") keys += read_file(entry.path()).value_or("");
    }
    EXPECT_NE(keys.find("system.xa = 1.2\n"), std::string::npos) << keys;
    EXPECT_NE(keys.find("system.xb = 2.0\n"), std::string::npos) << keys;
    EXPECT_EQ(keys.find("system.xoff"), std::string::npos) << keys;

    // another version of the machine's module: another slice
    pkg_config = fake_pkg_config({{"xa", {"1.3", {"xb"}, {}, {"xa"}}}, {"xb", {"2.0", {}, {}, {"xb"}}}}, system.path());
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building b 2.0"), std::string::npos) << err.str();
}

// What a tool's program loads (build-lua-api.md 8): the system's, or a library of `[tool] link` (recipe-toml.md 3.1)
TEST_F(builder_test, checks_what_programs_load)
{
    toolchain.system = std::set<std::string>{"libc.so.6"};
    project.write("otok.toml", manifest + "[tool-deps.srv]\nrecipe = { path = \"recipes/srv\" }\ndeliver = true\n");
    auto const srv_loads = [&](std::string const& loaded, std::string const& link = "") {
        project.write("recipes/srv/recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"srv\"\nname = \"srv\"\nversion = \"1.0\"\nrevision = 1\nlicense = \"MIT\"\n"
            "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
            "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"srv\"]\n" + link);
        project.write("recipes/srv/build.lua",
            "function build(slice)\n    otok.write(slice.prefix .. '/sbin/srv', " + test::lua_bytes(test::elf_image(1) + loaded + '\0') + ")\n"
            "    return { programs = { srv = slice.prefix .. '/sbin/srv' } }\nend\n");
    };
    srv_loads("libc.so.6");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    srv_loads("libcrypt.so.1");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("/sbin/srv) loads 'libcrypt.so.1', which is neither its slice's, nor a dependency's, nor the system's"),
        std::string::npos) << err.str();

    srv_loads("libcrypt.so.1", "link = { libraries = [\"crypt\"] }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    // only what it names
    srv_loads("libpam.so.0", "link = { libraries = [\"crypt\"] }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("loads 'libpam.so.0'"), std::string::npos) << err.str();
}

TEST_F(builder_test, tool_dependencies_and_build_tools)
{
    write_recipe("gen", "1.0",
        "function build(slice)\n    assert(slice.is_tool)\n    otok.write(slice.prefix .. '/bin/gen', 'generator')\n"
        "    otok.write(slice.prefix .. '/lib/libgen.a', '!<arch>\\n')\n"
        "    return { libraries = { gen = slice.prefix .. '/lib/libgen.a' }, headers = slice.prefix }\nend\n");
    write_recipe("a", "1.0",
        "function build_tools(slice, options, deps)\n    assert(slice.is_tool == false and deps.b == nil)\n"
        "    otok.write(slice.prefix .. '/bin/own-tool', 'own')\nend\n"
        + build_lua("a", "    assert(otok.read(deps.tools.gen.bin .. '/gen') == 'generator')\n"
                         "    assert(otok.read(slice.tools.prefix .. '/bin/own-tool') == 'own')\n"),
        "[tool-deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n");
    project.write("otok.toml", manifest + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_LT(e.find("building tool gen 1.0"), e.find("building a 1.0 (build_tools)")) << e;
    EXPECT_LT(e.find("building a 1.0 (build_tools)"), e.find("building a 1.0 for")) << e;
    EXPECT_NE(out.str().find("slices: 3 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(entries(slices_of("a", "1.0")), 2u);  // build_tools and build
}

#ifdef _WIN32

namespace {

// Whether `file` carries a label below Medium, as a process of an AppContainer leaves on what it makes; and sets one.
bool low_label_of(std::filesystem::path const& file)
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

}  // namespace

// docs/PLAN.md decision 185: the programs of a tool slice of the cache lose a Low label before a build outside the
// AppContainer runs them; other files keep theirs
TEST_F(builder_test, clears_low_labels_of_tools_run_outside_the_sandbox)
{
    write_recipe("gen", "1.0",
        "function build(slice)\n    otok.write(slice.prefix .. '/bin/gen', 'generator')\n"
        "    otok.write(slice.prefix .. '/lib/libgen.a', '!<arch>\\n')\n"
        "    return { libraries = { gen = slice.prefix .. '/lib/libgen.a' }, headers = slice.prefix }\nend\n");
    std::string const tool_dep = "[tool-deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n";
    write_recipe("a", "1.0", build_lua("a"), tool_dep);
    project.write("otok.toml", manifest + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    ASSERT_EQ(entries(slices_of("gen", "1.0")), 1u);
    std::filesystem::path const prefix = std::filesystem::directory_iterator{slices_of("gen", "1.0")}->path() / "prefix";
    // as the AppContainer would have left them: a program and a text
    std::filesystem::path const program = prefix / "bin" / "gen.exe";
    std::filesystem::copy_file(path_from_utf8(OTOK_TEST_CHILD), program);
    ASSERT_TRUE(set_low_label(program));
    ASSERT_TRUE(set_low_label(prefix / "bin" / "gen"));
    // a's slice built again, gen's taken from the cache: in the AppContainer (builder_test builds in it on Windows) the
    // label stays, harming nothing; outside it, cleared
    write_recipe("a", "1.0", build_lua("a", "    otok.log('again')\n"), tool_dep);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(low_label_of(program));
    write_recipe("a", "1.0", build_lua("a", "    otok.log('once more')\n"), tool_dep);
    ASSERT_EQ(run({"install", "--no-sandbox"}), 0) << err.str();
    EXPECT_NE(err.str().find("building a 1.0"), std::string::npos) << err.str();
    EXPECT_FALSE(low_label_of(program)) << err.str();
    EXPECT_TRUE(low_label_of(prefix / "bin" / "gen"));
}

#endif

// a tool dependency asked for dynamic, whose recipe builds no static library (otok-toml.md 7, docs/PLAN.md decision 158)
TEST_F(builder_test, tool_dependencies_asked_for_dynamic)
{
    write_recipe("gen", "1.0",
        "function build(slice)\n    assert(slice.is_tool and slice.linkage == 'dynamic', slice.linkage)\n"
        "    otok.write(slice.prefix .. '/lib/libgen.so', '\\127ELF\\2\\1' .. string.rep('\\0', 10) .. '\\3\\0')\n"
        "    return { libraries = { gen = slice.prefix .. '/lib/libgen.so' }, headers = slice.prefix }\nend\n");
    std::string text = read_file(project.path() / "recipes" / "gen" / "recipe.toml").value_or("");
    text.replace(text.find("description = "), 0, "linkage = [\"dynamic\"]\n");
    project.write("recipes/gen/recipe.toml", text);
    std::string const tool_dep = "[tool-deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n";
    write_recipe("a", "1.0", build_lua("a", "    assert(deps.tools.gen.linkage == 'dynamic')\n"), tool_dep + "linkage = \"dynamic\"\n");
    project.write("otok.toml", manifest + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    // nobody asks for it: static, which its recipe does not build
    write_recipe("a", "1.0", build_lua("a"), tool_dep);
    EXPECT_EQ(run({"update"}), 1);
    EXPECT_NE(err.str().find("gen 1.0 cannot be built as static libraries for 'native' (its recipe builds 'dynamic'): a tool dependency is "
                             "static unless asked for dynamic"),
        std::string::npos)
        << err.str();
}

// a library with build_tools that is a dependency and a tool package for the same slice: their build_tools in work
// directories of their own (cache.md 7.1; boost of an iOS project and of a tool built for the Mac, both macosx-arm64)
TEST_F(builder_test, build_tools_of_a_library_and_its_tool_package)
{
    write_recipe("gen", "1.0",
        "function build_tools(slice)\n"
        "    assert((slice.source:find('-tool-tools', 1, true) ~= nil) == slice.is_tool, slice.source)\n"
        "    otok.write(slice.prefix .. '/bin/own-tool', 'own')\nend\n"
        + build_lua("gen", "    assert(otok.read(slice.tools.prefix .. '/bin/own-tool') == 'own')\n"));
    write_recipe("a", "1.0", build_lua("a"), "[tool-deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n");
    write_recipe("b", "1.0", build_lua("b"));
    project.write("otok.toml", manifest + "[deps.gen]\nrecipe = { path = \"recipes/gen\" }\n[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building tool gen 1.0 (build_tools)"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("building gen 1.0 (build_tools)"), std::string::npos) << err.str();
    EXPECT_EQ(entries(slices_of("gen", "1.0")), 4u);  // build_tools and build, of each
}

TEST_F(builder_test, patches_and_resources)
{
    if (!find_git(current_environment())) {
#ifdef _WIN32
        // otok looks for git in PATH; the usual installation is not always in the PATH tests run with
        if (auto git = test::find_test_git()) {
            char const* old = std::getenv("PATH");  // case-insensitive; the variable is often spelled "Path"
            std::string const path = path_to_utf8(git->program.parent_path()) + ";" + (old ? old : "");
            _putenv_s("PATH", path.c_str());
        }
#endif
        if (!find_git(current_environment())) GTEST_SKIP() << "git is not in PATH";
    }
    // a machine whose git writes CRLF (Git for Windows' system gitconfig sets core.autocrlf): the patched file keeps the
    // lines of the source and the patch (decision 182)
    upstream.write("crlf.gitconfig", "[core]\n\tautocrlf = true\n\teol = crlf\n");
    struct global_gitconfig
    {
        std::optional<std::string> old;
        explicit global_gitconfig(std::string const& file)
        {
            if (char const* v = std::getenv("GIT_CONFIG_GLOBAL")) old = v;
            set(file);
        }
        ~global_gitconfig() { set(old.value_or("")); }
        static void set(std::string const& value)
        {
#ifdef _WIN32
            _putenv_s("GIT_CONFIG_GLOBAL", value.c_str());
#else
            if (value.empty()) ::unsetenv("GIT_CONFIG_GLOBAL");
            else ::setenv("GIT_CONFIG_GLOBAL", value.c_str(), 1);
#endif
        }
    } const crlf{path_to_utf8(upstream.path() / "crlf.gitconfig")};
    upstream.write("data.txt", "data\n");
    std::string const data_sha = sha256_file(upstream.path() / "data.txt").value_or("?");
    project.write("recipes/b/patches/fix.patch", "--- a/b.c\n+++ b/b.c\n@@ -1 +1 @@\n-int b;\n+int b = 2;\n");
    write_recipe("b", "2.0",
        build_lua("b", "    assert(otok.read('b.c') == 'int b = 2;\\n', otok.read('b.c'))\n"
                       "    assert(otok.read('data/data.txt') == 'data\\n')\n"),
        options_of_b + "[[resource]]\nname = \"data\"\nurl = \"" + file_url(upstream.path() / "data.txt") + "\"\nsha256 = \"" + data_sha
            + "\"\nunpack = false\ndest = \"data/data.txt\"\n",
        "patches = [\"patches/fix.patch\"]\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    project.write("recipes/b/patches/fix.patch", "--- a/b.c\n+++ b/b.c\n@@ -1 +1 @@\n-int c;\n+int b = 2;\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the patch 'patches/fix.patch' does not apply"), std::string::npos) << err.str();
}

TEST_F(builder_test, file_options_conditional_resources_and_data)
{
    upstream.write("extra.txt", "extra\n");
    std::string const extra_sha = sha256_file(upstream.path() / "extra.txt").value_or("?");
    // b reads the project's file, needs the resource only with it, and returns a data file
    auto const script = [](std::string const& data) {
        return "function build(slice, options, deps)\n"
        "    local data = " + data + "\n"
        "    if options.filter then\n"
        "        assert(otok.read(slice.resources.extra) == 'extra\\n')\n"
        "        data = otok.read(options.filter)\n"
        "    else\n"
        "        assert(options.filter == false and slice.resources.extra == nil)\n"
        "    end\n"
        "    otok.write(slice.prefix .. '/share/b.dat', data)\n"
        "    otok.write(slice.prefix .. '/lib/libb.a', '!<arch>\\n')\n"
        "    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n"
        "    return { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix .. '/include',\n"
        "        data = { ['b.dat'] = slice.prefix .. '/share/b.dat' } }\n"
        "end\n";
    };
    std::string const options = options_of_b + "[options.filter]\ntype = \"file\"\ndoc = \"d\"\n";
    write_recipe("b", "2.0", script("'all\\n'"), options + "[[resource]]\nname = \"extra\"\nurl = \"" + file_url(upstream.path() / "extra.txt")
        + "\"\nsha256 = \"" + extra_sha + "\"\nunpack = false\nwhen = { option = \"filter\" }\n");
    std::filesystem::path const output = project.path() / "Otok";
    // the key of b's slice whose filter is `value`
    auto const key_of_b = [&](std::string const& value) {
        for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
            std::string key = read_file(d.path() / "key.txt").value_or("");
            if (key.find("option.filter = " + value + "\n") != std::string::npos) return key;
        }
        return std::string{};
    };

    // without a file: no resource, the default data
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("inputs in the cache: 2 sources\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "b" / "data" / "b.dat").value_or("?"), "all\n");
    std::string key = key_of_b("none");
    ASSERT_FALSE(key.empty());
    EXPECT_EQ(key.find("resource.extra"), std::string::npos) << key;

    // with a file: its contents in the key, the resource fetched and given
    project.write("filters/f.json", "keep\n");
    project.write("otok.toml", manifest + "options = { filter = \"filters/./f.json\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("inputs in the cache: 2 sources, 1 resource\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "b" / "data" / "b.dat").value_or("?"), "keep\n");
    key = key_of_b("sha256:f660a7996deacfbc7560e4240054a8ad82eb02fe25a95064257e07084bcacb85");
    ASSERT_FALSE(key.empty());
    EXPECT_NE(key.find("resource.extra = archive:" + extra_sha + "\n"), std::string::npos) << key;
    EXPECT_EQ(key.find("filters"), std::string::npos) << key;

    // the same contents elsewhere build nothing; other contents rebuild
    project.write("other/g.json", "keep\n");
    project.write("otok.toml", manifest + "options = { filter = \"other/g.json\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    project.write("other/g.json", "other\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "b" / "data" / "b.dat").value_or("?"), "other\n");
    EXPECT_TRUE(toolchain.bundled.empty());

    // bundle-data reaches the target and the package key (otok-toml.md 6, cache-key.md 4), not the slices
    project.write("otok.toml", manifest + "options = { filter = \"other/g.json\" }\nbundle-data = true\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(toolchain.bundled, std::set<std::string>{"b"});
    bool keyed = false;
    for (auto const& d : std::filesystem::directory_iterator{cache.path() / "builds" / "b" / "2.0-r1" / "packages"}) {
        keyed = keyed || read_file(d.path() / "key.txt").value_or("").find("bundle-data = true\n") != std::string::npos;
    }
    EXPECT_TRUE(keyed);

    // a path out of the project, a missing file
    project.write("otok.toml", manifest + "options = { filter = \"../g.json\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("option 'filter' expects a path of a file inside the project, relative to otok.toml, not '../g.json'"), std::string::npos) << err.str();
    project.write("otok.toml", manifest + "options = { filter = \"missing.json\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the file 'missing.json' of option 'filter': "), std::string::npos) << err.str();

    // every slice returns the same data
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\", \"release\"]\n"
                               "[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    write_recipe("b", "2.0", script("slice.configuration"), options);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the data file 'b.dat' differs between "), std::string::npos) << err.str();
}

// cache.md 6.2: result.toml is written relative to the prefix, and a path it cannot be written so for fails the build
TEST(builder, writes_the_result_relative_to_the_prefix)
{
    test::temp_dir dir;
    dir.write("prefix/bin/tool", "x\n");
    dir.write("other/tool", "x\n");
    std::filesystem::path const root = std::filesystem::canonical(dir.path());
    build_output built;
    built.programs.emplace("tool", root / "prefix" / "bin" / "tool");
    auto text = detail::write_result(built, root / "prefix");
    ASSERT_TRUE(text) << text.error().message;
    EXPECT_NE(text->find("[programs]\n\"tool\" = \"bin/tool\"\n"), std::string::npos) << *text;

    built.programs.emplace("other", root / "other" / "tool");
    auto outside = detail::write_result(built, root / "prefix");
    ASSERT_FALSE(outside);
    EXPECT_EQ(outside.error().message, "cannot record programs.other ('" + path_to_utf8((root / "other" / "tool").generic_u8string())
        + "') relative to the slice's prefix ('" + path_to_utf8((root / "prefix").generic_u8string()) + "')");
#ifdef _WIN32
    // another drive: lexically_relative gives nothing, which was written as "" (the cache-dir with '/' of otok 0.5.4)
    build_output elsewhere;
    elsewhere.programs.emplace("tool", std::filesystem::path{"Q:\\prefix\\bin\\tool.exe"});
    EXPECT_FALSE(detail::write_result(elsewhere, root / "prefix"));
#endif
}

TEST(builder, key_text_is_sorted_lines)
{
    EXPECT_EQ(key_text({{"slice", "native-arm64"}, {"dep.zlib", "abc"}, {"library", "a"}}),
        "dep.zlib = abc\nlibrary = a\nslice = native-arm64\n");
    EXPECT_EQ(package_key("protobuf", true), "tool:protobuf");
    EXPECT_EQ(package_key("zlib", false), "zlib");
}

// The programs of delivered tools for MSBuild and CMake (otok-toml.md 7.1, docs/PLAN.md decision 118)
TEST(packager, writes_the_consumer_files_of_tools)
{
    EXPECT_EQ(tool_variable_name("bison"), "bison");
    EXPECT_EQ(tool_variable_name("annium-compile"), "annium_compile");
    EXPECT_EQ(tool_variable_name("g++"), "g__");
    std::vector<delivered_tool> const tools{
        {"bison", "k1", {}, {{"bison", "bin/win_bison.exe"}}},
        {"odd", "k2", {}, {{"a-b", "bin/a&b;$x%.exe"}, {"c", "bin/c \"1\".exe"}}},
    };
    EXPECT_EQ(tools_msbuild_text(tools),
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<!-- Generated by otok; do not edit. The programs of the tools with 'deliver' in otok.toml (otok-toml.md 7.1):\n"
        "     import this file from the project or its Directory.Build.props. -->\n"
        "<Project>\n  <PropertyGroup>\n"
        "    <OtokTool_bison>$(MSBuildThisFileDirectory)bison\\bin\\win_bison.exe</OtokTool_bison>\n"
        "    <OtokTool_a_b>$(MSBuildThisFileDirectory)odd\\bin\\a&amp;b%3b%24x%25.exe</OtokTool_a_b>\n"
        "    <OtokTool_c>$(MSBuildThisFileDirectory)odd\\bin\\c \"1\".exe</OtokTool_c>\n"
        "  </PropertyGroup>\n</Project>\n");
    EXPECT_EQ(tools_cmake_text(tools),
        "# Generated by otok; do not edit. The programs of the tools with 'deliver' in otok.toml (otok-toml.md 7.1):\n"
        "# include() this file.\n"
        "set(Otok_TOOL_bison \"${CMAKE_CURRENT_LIST_DIR}/bison/bin/win_bison.exe\")\n"
        "set(Otok_TOOL_a_b \"${CMAKE_CURRENT_LIST_DIR}/odd/bin/a&b\\;\\$x%.exe\")\n"
        "set(Otok_TOOL_c \"${CMAKE_CURRENT_LIST_DIR}/odd/bin/c \\\"1\\\".exe\")\n");
}

// [tool-deps] with `deliver` (otok-toml.md 7.1): a root of the tool resolution, its tool slice in the tools output
TEST_F(builder_test, delivers_tools)
{
    auto const tool_recipe = [&](std::string const& library, std::string const& extra, std::string const& lua, std::string const& program = {}) {
        project.write("recipes/" + library + "/recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"" + library + "\"\nname = \"" + library + "\"\nversion = \"1.0\"\nrevision = 1\nlicense = \"MIT\"\n"
            "license-files = [\"LICENSE\"]\ndescription = \"Test.\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
            "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"" + (program.empty() ? library : program) + "\"]\n" + extra);
        project.write("recipes/" + library + "/build.lua", lua);
    };
    // a tool package runs its build_tools too (b2 of boost for MSVC)
    tool_recipe("gen", "[toolchains]\nhelper = { default-recipe = \"p/helper\" }\n",
        "function build_tools(slice)\n    otok.write(slice.prefix .. '/bin/b2.exe', 'b2')\nend\n"
        "function build(slice)\n    assert(slice.toolchains.helper)\n    assert(otok.read(slice.tools.prefix .. '/bin/b2.exe') == 'b2')\n"
        "    otok.write(slice.prefix .. '/bin/gen.exe', 'gen')\n"
        "    otok.write(slice.prefix .. '/share/gen/data.txt', 'data')\n    return { programs = { gen = slice.prefix .. '/bin/gen.exe' } }\nend\n");
    tool_recipe("helper", "", "function build(slice)\n    otok.write(slice.prefix .. '/bin/helper.exe', 'helper')\n"
        "    return { programs = { helper = slice.prefix .. '/bin/helper.exe' } }\nend\n");
    std::string const tools = "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n[tool-deps.helper]\nrecipe = { path = \"recipes/helper\" }\n";
    std::filesystem::path const output = project.path() / "Otok";

    // not delivered: nothing uses it
    project.write("otok.toml", manifest + tools);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("[tool-deps.gen] is not used"), std::string::npos) << err.str();
    EXPECT_FALSE(std::filesystem::exists(output / "tools"));

    // the lock has no tool package for it yet
    project.write("otok.toml", manifest + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\ndeliver = true\n"
        "[tool-deps.helper]\nrecipe = { path = \"recipes/helper\" }\n");
    EXPECT_EQ(run({"install", "--locked"}), 1);
    EXPECT_NE(err.str().find("otok.lock is out of date (--locked):\n  tool added gen 1.0 (r1)\n"), std::string::npos) << err.str();

    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("is not used"), std::string::npos) << err.str();
    EXPECT_LT(err.str().find("building tool helper 1.0"), err.str().find("building tool gen 1.0 (build_tools)")) << err.str();
    EXPECT_LT(err.str().find("building tool gen 1.0 (build_tools)"), err.str().find("building tool gen 1.0 for")) << err.str();
    EXPECT_NE(out.str().find("tools 'Otok/tools': 1 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "tools" / "gen" / "bin" / "gen.exe").value_or("?"), "gen");
    EXPECT_EQ(read_file(output / "tools" / "gen" / "share" / "gen" / "data.txt").value_or("?"), "data");
    EXPECT_FALSE(std::filesystem::exists(output / "tools" / "helper"));
    EXPECT_EQ(read_file(output / "tools" / "otok-tools.toml").value_or("?"),
        "# Generated by otok; do not edit. The programs of the tools with 'deliver' in otok.toml (otok-toml.md 7.1),\n"
        "# relative to this file.\nformat = 1\n\n[programs.\"gen\"]\n\"gen\" = \"gen/bin/gen.exe\"\n");
    EXPECT_NE(read_file(output / "tools" / "otok-tools.props").value_or("?").find(
                  "    <OtokTool_gen>$(MSBuildThisFileDirectory)gen\\bin\\gen.exe</OtokTool_gen>\n"), std::string::npos);
    EXPECT_NE(read_file(output / "tools" / "otok-tools.cmake").value_or("?").find(
                  "set(Otok_TOOL_gen \"${CMAKE_CURRENT_LIST_DIR}/gen/bin/gen.exe\")\n"), std::string::npos);
    std::string const state = read_file(output / "tools" / ".otok-output.toml").value_or("?");
    EXPECT_NE(state.find("[packages]\ngen = \""), std::string::npos) << state;
    EXPECT_TRUE(std::filesystem::exists(output / "a" / "include" / "a.h"));
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("[[tool-package]]\nlibrary = \"gen\""), std::string::npos) << lock;
    ASSERT_EQ(run({"install", "--locked"}), 0) << err.str();
    EXPECT_NE(out.str().find("tools 'Otok/tools': 0 copied, 1 unchanged, 0 removed\n"), std::string::npos) << out.str();

    // a change of the tool's slice copies it again
    project.write("recipes/gen/build.lua", "function build(slice)\n    otok.write(slice.prefix .. '/bin/gen.exe', 'gen 2')\n"
        "    return { programs = { gen = slice.prefix .. '/bin/gen.exe' } }\nend\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("tools 'Otok/tools': 1 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "tools" / "gen" / "bin" / "gen.exe").value_or("?"), "gen 2");
    EXPECT_FALSE(std::filesystem::exists(output / "tools" / "gen" / "share"));

    // where a library of the output is
    project.write("otok.toml", "[otok]\nformat = 1\ntools-output = \"Otok/a\"\n" + manifest.substr(std::string{"[otok]\nformat = 1\n"}.size())
        + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\ndeliver = true\n[tool-deps.helper]\nrecipe = { path = \"recipes/helper\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("'tools-output' of [otok] ('Otok/a') is where the output 'Otok' has 'a'; set another 'tools-output'"), std::string::npos) << err.str();

    // two programs of one name in the consumer files
    tool_recipe("dash", "", "function build(slice)\n    otok.write(slice.prefix .. '/bin/a.exe', 'a')\n"
        "    return { programs = { [\"gen-x\"] = slice.prefix .. '/bin/a.exe' } }\nend\n", "gen-x");
    tool_recipe("underscore", "", "function build(slice)\n    otok.write(slice.prefix .. '/bin/b.exe', 'b')\n"
        "    return { programs = { gen_x = slice.prefix .. '/bin/b.exe' } }\nend\n", "gen_x");
    project.write("otok.toml", manifest + "[tool-deps.dash]\nrecipe = { path = \"recipes/dash\" }\ndeliver = true\n"
        "[tool-deps.underscore]\nrecipe = { path = \"recipes/underscore\" }\ndeliver = true\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the program 'gen-x' of [tool-deps.dash] and 'gen_x' of [tool-deps.underscore] are both OtokTool_gen_x and "
                             "Otok_TOOL_gen_x of the tools output; deliver one of them"), std::string::npos) << err.str();

    // no longer delivered: the tools output is removed
    project.write("otok.toml", manifest + tools);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_FALSE(std::filesystem::exists(output / "tools"));
    EXPECT_TRUE(std::filesystem::exists(output / "a" / "include" / "a.h"));
}

// `deliver` in [deps.<library>] (otok-toml.md 7.1, docs/PLAN.md decision 121): the programs named, of the library's tool slice
TEST_F(builder_test, delivers_the_tools_of_a_library)
{
    write_recipe("b", "2.0",
        "function build(slice, options, deps)\n    otok.write(slice.prefix .. '/lib/libb.a', '!<arch>\\n')\n"
        "    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n"
        "    local out = { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix .. '/include' }\n"
        "    if slice.is_tool then\n        otok.write(slice.prefix .. '/bin/bgen.exe', 'bgen')\n"
        "        otok.write(slice.prefix .. '/bin/bdump.exe', 'bdump')\n"
        "        out.programs = { bgen = slice.prefix .. '/bin/bgen.exe', bdump = slice.prefix .. '/bin/bdump.exe' }\n    end\n"
        "    return out\nend\n",
        options_of_b + "[tool]\nprograms = [\"bgen\", \"bdump\"]\n");
    std::filesystem::path const output = project.path() / "Otok";
    project.write("otok.toml", manifest + "deliver = [\"bgen\"]\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building tool b 2.0 for"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("tools 'Otok/tools': 1 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    EXPECT_EQ(read_file(output / "tools" / "otok-tools.toml").value_or("?"),
        "# Generated by otok; do not edit. The programs of the tools with 'deliver' in otok.toml (otok-toml.md 7.1),\n"
        "# relative to this file.\nformat = 1\n\n[programs.\"b\"]\n\"bgen\" = \"b/bin/bgen.exe\"\n");
    EXPECT_EQ(read_file(output / "tools" / "otok-tools.cmake").value_or("?").find("Otok_TOOL_bdump"), std::string::npos);
    EXPECT_EQ(read_file(output / "tools" / "b" / "bin" / "bdump.exe").value_or("?"), "bdump");  // the whole prefix
    EXPECT_TRUE(std::filesystem::exists(output / "b" / "include" / "b.h"));                     // and the library, as before
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("[[tool-package]]\nlibrary = \"b\"\n"), std::string::npos) << lock;
    ASSERT_EQ(run({"install", "--locked"}), 0) << err.str();

    // every program; the options of the tool from [tool-deps]
    project.write("otok.toml", manifest + "deliver = true\n[tool-deps.b]\nrecipe = { path = \"recipes/b\" }\noptions = { level = 3 }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(read_file(output / "tools" / "otok-tools.toml").value_or("?").find("[programs.\"b\"]\n\"bdump\" = \"b/bin/bdump.exe\"\n"
                                                                                  "\"bgen\" = \"b/bin/bgen.exe\"\n"), std::string::npos);

    // a program the recipe does not build; a library without programs
    project.write("otok.toml", manifest + "deliver = [\"bgen\", \"bview\"]\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("'deliver' in deps.b names 'bview', which the recipe of 'b' 2.0 (native) does not build; its programs: 'bgen', 'bdump'"),
        std::string::npos) << err.str();
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n"
        "[deps.a]\nrecipe = { path = \"recipes/a\" }\ndeliver = true\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n"
        "[tool-deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("'deliver' in deps.a: the recipe of 'a' 1.0 (native) builds no programs"), std::string::npos) << err.str();

    // no longer delivered
    project.write("otok.toml", manifest);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_FALSE(std::filesystem::exists(output / "tools"));
}

TEST_F(builder_test, writes_the_output)
{
    std::string const lib_a = "liba.a";  // the name the build gave it, on every host (otok-toml.md 4.1)
    std::filesystem::path const output = project.path() / "Otok";
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("output 'Otok': 2 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    EXPECT_NE(err.str().find("packaging a 1.0 for native\n"), std::string::npos) << err.str();
    EXPECT_EQ(read_file(output / "a" / "include" / "a.h").value_or("?"), "int a;\n");
    EXPECT_EQ(read_file(output / "a" / "lib" / lib_a).value_or("?"), "!<arch>\n");
    EXPECT_FALSE(std::filesystem::exists(output / "a" / "key.txt"));
    // the license files and the acknowledgements (otok-toml.md 4.2)
    EXPECT_EQ(read_file(output / "a" / "licenses" / "LICENSE").value_or("?"), "The license of a.\r\n");
    EXPECT_EQ(read_file(output / "Acknowledgements.md").value_or("?"),
        "<!-- Generated by otok; do not edit. -->\n# Acknowledgements\n\nThis product includes the following libraries.\n"
        "\n## a 1.0\n\nLicense: MIT\n\n```text\nThe license of a.\n```\n"
        "\n## b 2.0\n\nLicense: MIT\n\n```text\nThe license of b.\n```\n");

    // the package entry and its key (cache-key.md 4)
    std::filesystem::path const packages = cache.path() / "builds" / "a" / "1.0-r1" / "packages";
    ASSERT_EQ(entries(packages), 1u);
    std::filesystem::path entry;
    for (auto const& d : std::filesystem::directory_iterator{packages}) {
        if (d.is_directory()) entry = d.path();
    }
    std::string const key = read_file(entry / "key.txt").value_or("?");
    EXPECT_NE(key.find("packager = 13\n"), std::string::npos) << key;
    EXPECT_NE(key.find("slice.native-" + machine_arch() + ".release = "), std::string::npos) << key;
    EXPECT_EQ(sha256_hex(key).substr(0, 32), entry.filename().string());
    std::string const state = read_file(output / ".otok-output.toml").value_or("?");
    EXPECT_NE(state.find("format = 1\n"), std::string::npos) << state;
    EXPECT_NE(state.find("a = \"" + sha256_hex(key) + "\"\n"), std::string::npos) << state;

    // nothing changed: nothing is packaged or copied
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("output 'Otok': 0 copied, 2 unchanged, 0 removed\n"), std::string::npos) << out.str();
    EXPECT_EQ(err.str().find("packaging"), std::string::npos) << err.str();

    // an option of b changes both packages; a library no longer resolved is removed
    project.write("otok.toml", manifest + "options = { level = 2 }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("output 'Otok': 2 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("output 'Otok': 1 copied, 0 unchanged, 1 removed\n"), std::string::npos) << out.str();
    EXPECT_FALSE(std::filesystem::exists(output / "a"));
    EXPECT_TRUE(std::filesystem::exists(output / "b" / "include" / "b.h"));
}

TEST_F(builder_test, writes_an_output_beyond_max_path)
{
    // what otok itself copies after the build, past 260 characters on Windows: a license file deep in the source, a data file
    // with a long name, an output deep in the project (docs/tasks/windows-long-paths-otok-files.md)
    std::string const deep = test::deep_path();
    std::string const data = std::string(240, 'd') + ".dat";
    std::filesystem::path const archive = upstream.path() / "b-deep.tar.gz";
    test::write_tar_gz(archive, {{"b-1.0/b.c", "int b;\n"}, {"b-1.0/" + deep + "/LICENSE", "The deep license of b.\n"}});
    urls["b"] = file_url(archive);
    hashes["b"] = sha256_file(archive).value_or("?");
    write_recipe("b", "2.0",
        "function build(slice, options, deps)\n"
        "    otok.write(slice.prefix .. '/lib/libb.a', '!<arch>\\n')\n"
        "    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n"
        "    otok.write(slice.prefix .. '/share/b.dat', 'data\\n')\n"
        "    return { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix .. '/include',\n"
        "        data = { ['" + data + "'] = slice.prefix .. '/share/b.dat' } }\n"
        "end\n",
        options_of_b);
    std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("?");
    std::string const files = "license-files = [\"LICENSE\"]";
    text.replace(text.find(files), files.size(), "license-files = [\"" + deep + "/LICENSE\"]");
    project.write("recipes/b/recipe.toml", text);
    std::string with_output = manifest;
    std::string const platforms = "platforms = [\"native\"]\n";
    with_output.insert(with_output.find(platforms) + platforms.size(), "output = \"" + deep + "/Otok\"\n");
    project.write("otok.toml", with_output);

    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find(": 2 copied, 0 unchanged, 0 removed\n"), std::string::npos) << out.str();
    std::filesystem::path const output = project.path() / path_from_utf8(deep) / "Otok";
    EXPECT_EQ(read_file(output / "b" / "licenses" / path_from_utf8(deep) / "LICENSE").value_or("?"), "The deep license of b.\n");
    EXPECT_EQ(read_file(output / "b" / "data" / path_from_utf8(data)).value_or("?"), "data\n");
    EXPECT_EQ(read_file(output / "a" / "include" / "a.h").value_or("?"), "int a;\n");
    EXPECT_NE(read_file(output / "Acknowledgements.md").value_or("").find("The deep license of b.\n"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(long_path(output / "b" / "key.txt")));

    // its state read back; a library no longer resolved removed
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find(": 0 copied, 2 unchanged, 0 removed\n"), std::string::npos) << out.str();
    with_output.erase(with_output.find("[deps.a]"), with_output.find("[deps.b]") - with_output.find("[deps.a]"));
    project.write("otok.toml", with_output);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find(": 0 copied, 1 unchanged, 1 removed\n"), std::string::npos) << out.str();
    EXPECT_FALSE(std::filesystem::exists(long_path(output / "a")));
}

TEST_F(builder_test, products_hold_the_dependencies_whose_condition_holds)
{
    // a needs b only with its option; the project names b itself, so b is built either way
    write_recipe("a", "1.0", build_lua("a"),
        "[options.with-b]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n"
        "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\nwhen = { option = \"with-b\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(toolchain.products, (std::vector<std::string>{"a.P: a/a", "b.P: b/b"}));

    toolchain.products.clear();
    project.write("otok.toml", manifest + "[deps.a.options]\nwith-b = true\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(toolchain.products, (std::vector<std::string>{"a.P: a/a b/b"}));
}

// a dependent's products leave out the libraries only alternatives hold (recipe-toml.md 11.2, docs/PLAN.md decision 174)
TEST_F(builder_test, products_leave_out_the_alternatives_of_dependencies)
{
    // b: P holds b and common, X and Y exclude each other (X with common too), Z holds X, free is in no product
    std::string lua = "function build(slice, options, deps)\n    local libraries = {}\n";
    for (std::string const name : {"b", "common", "x", "y", "z", "free"}) {
        lua += "    otok.write(slice.prefix .. '/lib/lib" + name + ".a', '!<arch>\\n')\n    libraries['" + name + "'] = slice.prefix .. '/lib/lib" + name + ".a'\n";
    }
    lua += "    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n    return { libraries = libraries, headers = slice.prefix .. '/include' }\nend\n";
    std::string const products = "[[product]]\nname = \"X\"\nlibraries = [\"x\", \"common\"]\nheaders = false\nalternatives = \"g\"\n"
                                 "[[product]]\nname = \"Y\"\nlibraries = [\"y\"]\nheaders = false\nalternatives = \"g\"\n"
                                 "[[product]]\nname = \"Z\"\nlibraries = [\"z\"]\nheaders = false\ndepends = [\"X\"]\n";
    write_recipe("b", "2.0", lua, options_of_b + products);
    std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("?");
    std::string const own = "libraries = [\"b\"]\n";
    text.replace(text.find(own), own.size(), "libraries = [\"b\", \"common\"]\n");
    project.write("recipes/b/recipe.toml", text);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::ranges::sort(toolchain.products);
    EXPECT_EQ(toolchain.products, (std::vector<std::string>{"a.P: a/a b/b b/common b/free", "b.P: b/b b/common", "b.X: b/x b/common",
                                      "b.Y: b/y", "b.Z: b/z b/x b/common"}));
}

// a static library inside a dynamic one: its products hold its headers, not its code (otok-toml.md 5, docs/PLAN.md decision 136)
TEST_F(builder_test, products_of_a_dynamic_library_hold_the_headers_of_static_ones_inside)
{
    for (std::string const library : {"a", "b"}) {
        std::string text = read_file(project.path() / "recipes" / library / "recipe.toml").value_or("?");
        text.insert(text.find("revision = 1\n") + 13, "linkage = [\"static\", \"dynamic\"]\n");
        project.write("recipes/" + library + "/recipe.toml", text);
    }
    project.write("otok.toml", manifest + "[profile.dynamic.native]\nlinkage = \"dynamic\"\n[profile.dynamic]\ndeps.b = { linkage = \"static\" }\n");
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    std::ranges::sort(toolchain.products);
    EXPECT_EQ(toolchain.products, (std::vector<std::string>{"a.P: a/a (headers of b/b)", "b.P: b/b"}));

    // static, it holds the code (b's package is the same, from the cache)
    toolchain.products.clear();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(toolchain.products, (std::vector<std::string>{"a.P: a/a b/b"}));
}

// a define of the static library only (recipe-toml.md 9.1, docs/PLAN.md decision 138)
TEST_F(builder_test, a_define_follows_the_linkage)
{
    std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("?");
    text.insert(text.find("revision = 1\n") + 13, "linkage = [\"static\", \"dynamic\"]\n");
    std::string const libraries = "libraries = [\"b\"]\n";
    text.insert(text.find(libraries) + libraries.size(),
        "defines = [{ define = \"B_STATIC\", when = { linkage = \"static\" } }, { define = \"B_DLL\", when = { not = { linkage = \"static\" } } }]\n");
    project.write("recipes/b/recipe.toml", text);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(std::ranges::find(toolchain.products, "b.P: b/b [B_STATIC]"), toolchain.products.end()) << testing::PrintToString(toolchain.products);

    toolchain.products.clear();
    project.write("otok.toml", manifest + "[profile.dynamic]\ndeps.b = { linkage = \"dynamic\" }\n");
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    EXPECT_NE(std::ranges::find(toolchain.products, "b.P: b/b [B_DLL]"), toolchain.products.end()) << testing::PrintToString(toolchain.products);
}

// the defines of a dependency's products in its dependents' slices (build-lua-api.md 3.1, 4; docs/PLAN.md decision 139)
TEST_F(builder_test, a_dependent_is_compiled_with_the_defines_of_its_dependencies)
{
    std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("?");
    text.insert(text.find("revision = 1\n") + 13, "linkage = [\"static\", \"dynamic\"]\n");
    std::string const libraries = "libraries = [\"b\"]\n";
    text.insert(text.find(libraries) + libraries.size(),
        "defines = [\"B_API=1\", { define = \"B_STATIC\", when = { linkage = \"static\" } }]\n");
    project.write("recipes/b/recipe.toml", text);
    auto const a_checks = [&](std::string const& defines) {
        write_recipe("a", "1.0", build_lua("a",
            "    assert(table.concat(deps.b.defines, ' ') == '" + defines + "', table.concat(deps.b.defines, ' '))\n"
            "    local function flags(list)\n"
            "        local found = {}\n"
            "        for _, f in ipairs(list) do if f:sub(1, 2) == '-D' and f:sub(3, 3) == 'B' then found[#found + 1] = f end end\n"
            "        return table.concat(found, ' ')\n"
            "    end\n"
            "    local expected = ('" + defines + "'):gsub('(%S+)', '-D%1')\n"
            "    assert(flags(slice.toolchain.cflags) == expected, flags(slice.toolchain.cflags))\n"
            "    assert(flags(slice.toolchain.cxxflags) == expected, flags(slice.toolchain.cxxflags))\n"
            "    assert(slice.toolchain.cflags[#slice.toolchain.cflags] == '-fake-project', slice.toolchain.cflags[#slice.toolchain.cflags])\n"),
            "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    };
    std::string const flagged = manifest + "[profile.p]\ndeps.a = { cflags = [\"-fake-project\"] }\n";
    a_checks("B_API=1 B_STATIC");
    project.write("otok.toml", flagged);
    ASSERT_EQ(run({"install", "--profile", "p"}), 0) << err.str();
    bool keyed = false;
    for (auto const& d : std::filesystem::recursive_directory_iterator(cache.path() / "builds" / "a")) {
        if (d.path().filename() == "key.txt") keyed = keyed || read_file(d.path()).value_or("").find("defines = [\"B_API=1\", \"B_STATIC\"]\n") != std::string::npos;
    }
    EXPECT_TRUE(keyed);

    a_checks("B_API=1");
    project.write("otok.toml", flagged + "deps.b = { linkage = \"dynamic\" }\n");
    ASSERT_EQ(run({"install", "--profile", "p"}), 0) << err.str();
}

// the copies of a static library inside a dynamic one (otok-toml.md 5, docs/PLAN.md decision 136)
TEST_F(builder_test, copies_of_static_libraries)
{
    std::string text = read_file(project.path() / "recipes" / "a" / "recipe.toml").value_or("?");
    text.insert(text.find("revision = 1\n") + 13, "linkage = [\"static\", \"dynamic\"]\n");
    project.write("recipes/a/recipe.toml", text);
    std::string const copies = "the consumer gets the code of the static library 'b' twice or more, each copy with its own global state: inside 'a', "
                               "and through the products of [deps] ('b')";

    // b builds static only: the target table's dynamic falls back, and the copies are an error
    project.write("otok.toml", manifest + "[profile.dynamic.native]\nlinkage = \"dynamic\"\n");
    EXPECT_EQ(run({"install", "--profile", "dynamic"}), 1);
    EXPECT_NE(out.str().find("note: b: static, its recipe builds no dynamic library for 'native'\n"), std::string::npos) << out.str();
    for (std::string const& part : {copies, std::string{"'b' is static as the target table falls back (its recipe builds no dynamic library for 'native'), "
                                                        "which nobody chose. Choose one: [deps.b] linkage = \"static\" takes the copies; "
                                                        "linkage = \"static\" for 'a' in [deps.<library>] or a profile's deps.<library> puts none inside them; "
                                                        "or [deps.b] link = false if it is there only for its version, options, flags or data"}}) {
        EXPECT_NE(err.str().find(part), std::string::npos) << part << "\n" << err.str();
    }

    // chosen: a warning
    project.write("otok.toml", manifest + "[profile.dynamic.native]\nlinkage = \"dynamic\"\n[profile.dynamic]\ndeps.b = { linkage = \"static\" }\n");
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the output 'Otok': " + copies), std::string::npos) << err.str();

    // not linked by the consumer: no copy of its own, so nothing reported (docs/PLAN.md decision 167)
    project.write("otok.toml", manifest + "link = false\n[profile.dynamic.native]\nlinkage = \"dynamic\"\n");
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    EXPECT_EQ(err.str().find("twice or more"), std::string::npos) << err.str();
}

// a library of [deps] the consumer does not link (otok-toml.md 5, docs/PLAN.md decision 167): no copy, its data kept
TEST_F(builder_test, a_dependency_the_consumer_does_not_link)
{
    std::string text = read_file(project.path() / "recipes" / "a" / "recipe.toml").value_or("?");
    text.insert(text.find("revision = 1\n") + 13, "linkage = [\"static\", \"dynamic\"]\n");
    project.write("recipes/a/recipe.toml", text);
    write_recipe("b", "2.0",
        "function build(slice, options, deps)\n"
        "    otok.write(slice.prefix .. '/share/b.dat', 'data\\n')\n"
        "    otok.write(slice.prefix .. '/lib/libb.a', '!<arch>\\n')\n"
        "    otok.write(slice.prefix .. '/include/b.h', 'int b;\\n')\n"
        "    return { libraries = { b = slice.prefix .. '/lib/libb.a' }, headers = slice.prefix .. '/include',\n"
        "        data = { ['b.dat'] = slice.prefix .. '/share/b.dat' } }\n"
        "end\n",
        options_of_b);
    std::filesystem::path const b = project.path() / "Otok" / "b";
    std::string const dynamic_a = "[profile.dynamic]\ndeps.a = { linkage = \"dynamic\" }\n";
    std::string const copies = "the consumer gets the code of the static library 'b' twice or more";
    auto const state_of_b = [&] {
        auto state = read_file(project.path() / "Otok" / ".otok-output.toml").value_or("");
        std::size_t const at = state.find("b = ");
        return at == std::string::npos ? std::string{} : state.substr(at, state.find('\n', at) - at);
    };

    // b of [deps] beside a dynamic a holding it: a copy through its own products, as before
    project.write("otok.toml", manifest + dynamic_a);
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    EXPECT_NE(err.str().find(copies), std::string::npos) << err.str();
    EXPECT_TRUE(std::filesystem::exists(b / "lib"));

    // link = false: no warning; b does not exist for the consumer, its headers, data and licenses stay
    project.write("otok.toml", manifest + "link = false\n" + dynamic_a);
    ASSERT_EQ(run({"install", "--profile", "dynamic"}), 0) << err.str();
    EXPECT_EQ(err.str().find(copies), std::string::npos) << err.str();
    EXPECT_FALSE(std::filesystem::exists(b / "lib"));
    EXPECT_EQ(read_file(b / "include" / "b.h").value_or("?"), "int b;\n");
    EXPECT_EQ(read_file(b / "data" / "b.dat").value_or("?"), "data\n");
    EXPECT_TRUE(std::filesystem::exists(b / "licenses" / "LICENSE"));
    EXPECT_TRUE(state_of_b().ends_with(" headers\"")) << state_of_b();
    // the slices are the same: the key changes the output alone
    EXPECT_NE(out.str().find("(2 from the cache)"), std::string::npos) << out.str();

    // a static a holds b's code in its products: b exists
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(b / "lib"));
    EXPECT_FALSE(state_of_b().ends_with(" headers\"")) << state_of_b();

    // b named for its data alone, nothing depending on it: it does not exist either
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[deps.b]\nrecipe = { path = \"recipes/b\" }\nlink = false\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_FALSE(std::filesystem::exists(b / "lib"));
    EXPECT_EQ(read_file(b / "data" / "b.dat").value_or("?"), "data\n");
}

TEST(static_copies, counts_the_dynamic_libraries_and_the_products_of_deps)
{
    product pa{}, pb{}, pc{};
    pa.name = "A";
    pb.name = "B";
    pc.name = "C";
    auto const package = [](std::string const& library, std::string const& linkage, bool direct, std::vector<output_product> products,
                             std::vector<std::string> inside = {}, std::string fallback = {}) {
        packaged p;
        p.library = library;
        p.libraries = {library};
        p.linkage = linkage;
        p.direct = direct;
        p.products = std::move(products);
        p.static_inside = std::move(inside);
        p.linkage_fallback = std::move(fallback);
        return p;
    };
    // a dynamic holding b; b not in [deps]: one copy
    packaged a = package("a", "dynamic", true, {{&pa, {{"a", "a"}}, {}, {}, {}, {{"b", "b"}}}}, {"b"});
    packaged b = package("b", "static", false, {{&pb, {{"b", "b"}}, {}, {}, {}, {}}}, {}, "why");
    std::vector<packaged const*> packages{&a, &b};
    auto r = check_static_copies(packages);
    EXPECT_TRUE(r.errors.empty() && r.warnings.empty());

    // a second dynamic library holding it: two copies, without [deps]
    packaged c = package("c", "dynamic", true, {{&pc, {{"c", "c"}}, {}, {}, {}, {{"b", "b"}}}}, {"b"});
    packages.push_back(&c);
    r = check_static_copies(packages);
    ASSERT_EQ(r.errors.size(), 1u);
    EXPECT_NE(r.errors[0].find("twice or more, each copy with its own global state: inside 'a', inside 'c'; 'b' is static as the target table falls back (why)"),
        std::string::npos) << r.errors[0];
    EXPECT_EQ(r.errors[0].find("leave 'b' out of [deps]"), std::string::npos) << r.errors[0];
    // copies that do not disturb each other (decision 154): no error
    b.independent_copies = true;
    r = check_static_copies(packages);
    EXPECT_TRUE(r.errors.empty() && r.warnings.empty());
    b.independent_copies = false;

    // b in [deps] and chosen static: a warning, with a's copy and its own products
    b.direct = true;
    b.linkage_fallback.clear();
    packages.pop_back();
    r = check_static_copies(packages);
    EXPECT_TRUE(r.errors.empty());
    EXPECT_EQ(r.warnings, std::vector<std::string>{"the consumer gets the code of the static library 'b' twice or more, each copy with its own global state: "
                                                   "inside 'a', and through the products of [deps] ('b')"});
    // nor a warning
    b.independent_copies = true;
    r = check_static_copies(packages);
    EXPECT_TRUE(r.errors.empty() && r.warnings.empty());
    b.independent_copies = false;

    // in [deps] with link = false (docs/PLAN.md decision 167): its products are no copy
    b.direct = false;
    b.unlinked = true;
    r = check_static_copies(packages);
    EXPECT_TRUE(r.errors.empty() && r.warnings.empty());
    // the copies inside two dynamic libraries still are
    packages.push_back(&c);
    r = check_static_copies(packages);
    EXPECT_EQ(r.warnings, std::vector<std::string>{"the consumer gets the code of the static library 'b' twice or more, each copy with its own global state: "
                                                   "inside 'a', inside 'c'"});
}

// docs/PLAN.md decision 137: a static library inside dynamic ones alone does not exist for the consumer
// recipe-toml.md 3.3: the modules of [system] and those they require, their versions, files and libraries, each question
// asked once
TEST(system_modules, are_asked_of_the_machines_pkg_config)
{
    test::temp_dir dir;
    int runs = 0;
    system_pkg_config pkg_config{fake_pkg_config({{"xa", {"1.2", {"xb"}, {}, {"xa", "xa-util"}}}, {"xb", {"2.0", {}, {"xc", "xprivate-gone"}, {"xb"}}},
        {"xc", {"3", {}, {}, {}}}, {"xd", {"4", {"xgone"}, {}, {}}}}, dir.path(), &runs)};
    auto asked = pkg_config.ask({"xa"});
    ASSERT_TRUE(asked.has_value()) << asked.error().failure;
    ASSERT_EQ(asked->modules.size(), 3u);
    EXPECT_EQ(asked->modules[0].name, "xa");
    EXPECT_EQ(asked->modules[0].version, "1.2");
    EXPECT_EQ(asked->modules[0].file, dir.path() / "xa.pc");
    EXPECT_EQ(asked->modules[1].name, "xb");
    EXPECT_EQ(asked->modules[2].version, "3");
    // a module of Requires.private the machine lacks is left out: a dynamic build never needs it (Ubuntu's cups.pc)
    EXPECT_EQ(asked->modules.size(), 3u);
    // the libraries of their Libs, not of Libs.private
    EXPECT_EQ(asked->libraries, (std::vector<std::string>{"xa", "xa-util", "xb"}));
    int const first = runs;
    ASSERT_TRUE(pkg_config.ask({"xa"}).has_value());
    EXPECT_EQ(runs, first);

    // missing, among those of [system] or those they require
    auto missing = pkg_config.ask({"xa", "nope", "never"});
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().missing, (std::vector<std::string>{"nope", "never"}));
    auto required = pkg_config.ask({"xd"});
    ASSERT_FALSE(required.has_value());
    EXPECT_EQ(required.error().missing, std::vector<std::string>{"xgone"});

    // no pkg-config
    system_pkg_config none{[](std::vector<std::string> const&) -> result<pkg_config_output> { return fail("no pkg-config here"); }};
    auto failed = none.ask({"xa"});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().failure, "no pkg-config here");
}

// os-release(5): ID, then the words of ID_LIKE, quoted or not
TEST(system_modules, reads_the_distribution_of_os_release)
{
    EXPECT_EQ(os_release_distributions("NAME=\"Ubuntu\"\nID=ubuntu\nID_LIKE=\"debian foo\"\nVERSION_ID=\"26.04\"\n"),
        (std::vector<std::string>{"ubuntu", "debian", "foo"}));
    EXPECT_EQ(os_release_distributions("ID='fedora'\r\n"), std::vector<std::string>{"fedora"});
    EXPECT_TRUE(os_release_distributions("").empty());
}

TEST(static_copies, hidden_packages_are_inside_dynamic_libraries_alone)
{
    product pa{}, pb{}, pc{}, ps{};
    pa.name = "A";
    pb.name = "B";
    pc.name = "C";
    ps.name = "S";
    auto const package = [](std::string const& library, std::string const& linkage, bool direct, std::vector<output_product> products,
                             std::vector<std::string> inside = {}) {
        packaged p;
        p.library = library;
        p.libraries = {library};
        p.linkage = linkage;
        p.direct = direct;
        p.products = std::move(products);
        p.static_inside = std::move(inside);
        return p;
    };
    // a dynamic in [deps] with b static inside, c static inside b's path too
    packaged a = package("a", "dynamic", true, {{&pa, {{"a", "a"}}, {}, {}, {}, {{"b", "b"}, {"c", "c"}}}}, {"b", "c"});
    packaged b = package("b", "static", false, {{&pb, {{"b", "b"}, {"c", "c"}}, {}, {}, {}, {}}});
    packaged c = package("c", "static", false, {{&pc, {{"c", "c"}}, {}, {}, {}, {}}});
    std::vector<packaged const*> packages{&a, &b, &c};
    EXPECT_EQ(hidden_packages(packages), (std::set<std::string>{"b", "c"}));

    // b in [deps]: it exists, and so does c, whose code b's products hold
    b.direct = true;
    EXPECT_TRUE(hidden_packages(packages).empty());

    // a static library of [deps] holding c's code: c exists, b alone is inside a
    b.direct = false;
    packaged s = package("s", "static", true, {{&ps, {{"s", "s"}, {"c", "c"}}, {}, {}, {}, {}}});
    packages.push_back(&s);
    EXPECT_EQ(hidden_packages(packages), (std::set<std::string>{"b"}));

    // a library of headers only is never hidden
    b.libraries.clear();
    EXPECT_TRUE(hidden_packages(packages).empty());
    b.libraries = {"b"};

    // of [deps] with link = false (docs/PLAN.md decision 167): as if not there; hidden also when no dynamic library holds it
    b.unlinked = true;
    EXPECT_EQ(hidden_packages(packages), (std::set<std::string>{"b"}));
    packaged d = package("d", "static", false, {{&pb, {{"d", "d"}}, {}, {}, {}, {}}});
    d.unlinked = true;
    packages.push_back(&d);
    EXPECT_EQ(hidden_packages(packages), (std::set<std::string>{"b", "d"}));
    // held by an existing static library's products: it exists
    s.products[0].libraries.push_back({"d", "d"});
    EXPECT_EQ(hidden_packages(packages), (std::set<std::string>{"b"}));
    // its code reached by s's products, its libraries alternatives left to the consumer (docs/PLAN.md decision 174): it exists
    s.products[0].code_packages.push_back("b");
    EXPECT_TRUE(hidden_packages(packages).empty());
    s.products[0].code_packages.clear();
    // a dynamic one exists anyway
    b.linkage = "dynamic";
    EXPECT_TRUE(hidden_packages(packages).empty());
}

TEST_F(builder_test, checks_license_files_after_fetching)
{
    std::string text = read_file(project.path() / "recipes" / "b" / "recipe.toml").value_or("?");
    std::string const files = "license-files = [\"LICENSE\"]";
    text.replace(text.find(files), files.size(), "license-files = [\"LICENSE\", \"doc/NOTICE\"]");
    project.write("recipes/b/recipe.toml", text);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("b 2.0 (r1): the license file 'doc/NOTICE' named in license-files is not in the source"), std::string::npos) << err.str();
}

#ifndef _WIN32

// docs/PLAN.md decisions 28, 73: the processes of a build run in the sandbox
TEST_F(builder_test, builds_in_the_sandbox)
{
    // bwrap is looked up in the PATH otok has
    env["PATH"] = "/usr/bin:/bin";
    if (auto host = find_host_sandbox({{"PATH", env["PATH"]}}); host.kind == host_sandbox::mechanism::none) GTEST_SKIP() << host.why_not;
#ifdef __APPLE__
    std::string const unreachable = "out == 'Operation not permitted'";
#else
    // strerror(ENETUNREACH) of perl's C library: glibc's, or musl's (Alpine)
    std::string const unreachable = "out == 'Network is unreachable' or out == 'Network unreachable'";
#endif
    std::string const escape = path_to_utf8(std::filesystem::canonical(project.path()) / "escaped.txt");
    write_recipe("b", "2.0",
        build_lua("b",
            "    local out = otok.run({'/usr/bin/perl', '-MIO::Socket::INET', '-e', [[IO::Socket::INET->new(PeerAddr => '192.0.2.1:80', "
            "Timeout => 5) or print \"$!\"]]}, { capture = true })\n"
            "    assert(" + unreachable + ", out)\n"
            "    otok.run({'/bin/sh', '-c', 'echo x > \"" + escape + "\"'}, { check = false })\n"),
        options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_FALSE(std::filesystem::exists(escape));
    EXPECT_EQ(err.str().find("not isolated"), std::string::npos) << err.str();
}

#else

// docs/PLAN.md decision 103: the processes of a build run in the AppContainer
TEST_F(builder_test, builds_in_the_sandbox)
{
    std::string const escape = path_to_utf8(std::filesystem::canonical(project.path()) / "escaped.txt");
    write_recipe("b", "2.0", build_lua("b",
            // runs, NUL through the DLL; but writes nothing outside the work directory
            "    otok.run({[[C:\\Windows\\System32\\cmd.exe]], '/d', '/c', 'echo x> nul'})\n"
            "    otok.run({[[C:\\Windows\\System32\\cmd.exe]], '/d', '/c', [[echo x> \"" + escape + "\"]]}, { check = false })\n"),
        options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_FALSE(std::filesystem::exists(escape));
    EXPECT_EQ(err.str().find("not isolated"), std::string::npos) << err.str();
}

// docs/PLAN.md decision 109: a toolchain outside the cache the AppContainer cannot read fails the builds before any starts,
// saying how to open it; otok changes nothing there
TEST_F(builder_test, refuses_toolchains_the_sandbox_cannot_read)
{
    host_sandbox const host = find_host_sandbox({});
    ASSERT_EQ(host.kind, host_sandbox::mechanism::appcontainer) << host.why_not;
    // in the user's profile, which no AppContainer reads
    test::temp_dir ndk;
    ndk.write("bin/cc.txt", "the compiler\n");
    std::filesystem::path const root = std::filesystem::canonical(ndk.path());
    toolchain.read_paths = {ndk.path(), ndk.path() / "missing"};
    EXPECT_EQ(run({"install"}), 1);
    std::string const message = "the sandbox cannot read what the builds need; otok does not change the access of files outside its cache "
                                "(docs/PLAN.md decision 109):\n  '" + path_to_utf8(root) + "', for the toolchain of 'native' (the fake "
                                "toolchain 1)\nlet it read them, once (as their owner or an administrator):\n  icacls \"" + path_to_utf8(root)
        + "\" /grant \"*" + host.container + ":(OI)(CI)(RX)\"\nor build without the sandbox: --no-sandbox, OTOK_SANDBOX=0 or "
          "'sandbox = false' in config.toml";
    EXPECT_NE(err.str().find(message), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find(message), err.str().rfind(message)) << err.str();  // once
    // before any slice was built, and nothing granted
    EXPECT_FALSE(std::filesystem::exists(cache.path() / "builds" / "b")) << err.str();
    auto const unreadable = sandbox_unreadable(host, {root});
    ASSERT_TRUE(unreadable) << unreadable.error().message;
    EXPECT_EQ(*unreadable, (std::vector<std::filesystem::path>{root}));

    // opened as the message says, the builds go on
    sandbox_spec spec;
    spec.readable = {root};
    ASSERT_TRUE(grant_sandbox_access(host, spec));
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

#endif

TEST_F(builder_test, warns_when_the_sandbox_is_off)
{
    env["PATH"] = "/usr/bin:/bin";
    if (auto host = find_host_sandbox({{"PATH", env["PATH"]}}); host.kind == host_sandbox::mechanism::none) GTEST_SKIP() << host.why_not;
    env["OTOK_SANDBOX"] = "0";
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const warning = "warning: the sandbox is off (--no-sandbox, OTOK_SANDBOX or 'sandbox' in config.toml): builds are not isolated\n";
    EXPECT_NE(err.str().find(warning), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find(warning), err.str().rfind(warning)) << err.str();  // once
}

TEST_F(builder_test, builds_without_the_sandbox_when_asked)
{
    env["PATH"] = "/usr/bin:/bin";
    ASSERT_EQ(run({"install", "--no-sandbox"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the sandbox is off (--no-sandbox"), std::string::npos) << err.str();
}

// the scripts of a slice's bin (docs/PLAN.md decisions 159 and 160): a toolchain's program, a make with the jobserver as it
// takes it, a script by its interpreter, a program of the machine with its call recorded
TEST(builder, writes_the_launchers_of_a_slice)
{
    EXPECT_EQ(detail::program_launcher({"/opt/make 4.4/bin/make", {}, jobserver_protocol::named}),
        "#!/bin/sh\n# A program of this build's toolchains, written by otok (docs/PLAN.md decision 160): /opt/make 4.4/bin/make\n"
        "exec '/opt/make 4.4/bin/make' \"$@\"\n");
    std::string const old = detail::program_launcher({"/usr/bin/make", {}, jobserver_protocol::descriptors});
    EXPECT_NE(old.find("exec 3<>\"$fifo\" 4<>\"$fifo\"\n    MAKEFLAGS=\"$jobs --jobserver-auth=3,4\"\n"), std::string::npos) << old;
    EXPECT_TRUE(old.ends_with("exec '/usr/bin/make' \"$@\"\n")) << old;
    std::string const oldest = detail::program_launcher({"/usr/bin/make", {}, jobserver_protocol::old_descriptors});
    EXPECT_NE(oldest.find("MAKEFLAGS=\"-j --jobserver-fds=3,4\"\n"), std::string::npos) << oldest;
    EXPECT_NE(detail::program_launcher({"/it's/make"}).find("exec '/it'\\''s/make' \"$@\"\n"), std::string::npos);
    EXPECT_TRUE(detail::program_launcher({"/c/meson/meson.py", "/c/python/bin/python3"}).ends_with("exec '/c/python/bin/python3' '/c/meson/meson.py' \"$@\"\n"));
    EXPECT_EQ(detail::program_launcher({"/usr/bin/perl", {}, jobserver_protocol::none, "perl", "/w/work/bin/.undeclared"}),
        "#!/bin/sh\n# A program of the machine that the recipe does not declare in [toolchains], written by otok (docs/PLAN.md\n"
        "# decision 160): /usr/bin/perl, its call recorded\necho 'perl' >> '/w/work/bin/.undeclared'\nexec '/usr/bin/perl' \"$@\"\n");
    detail::launcher_spec unused;
    unused.unused = "perl";
    EXPECT_EQ(detail::program_launcher(unused), "#!/bin/sh\n# A program the recipe does not use, written by otok (docs/PLAN.md decision 162)\n"
        "echo 'otok: perl: this build does not use it ([toolchains] perl = false in its recipe)' >&2\nexit 127\n");
    EXPECT_EQ(std::vector<std::string>(detail::companion_programs("cmake").begin(), detail::companion_programs("cmake").end()),
        (std::vector<std::string>{"cpack", "ctest"}));
    EXPECT_TRUE(detail::companion_programs("perl").empty());
    EXPECT_EQ(std::vector<std::string>(detail::program_aliases("make").begin(), detail::program_aliases("make").end()),
        (std::vector<std::string>{"gmake"}));
    EXPECT_TRUE(detail::program_aliases("cmake").empty());
}

// a path of a script that the build wrote down is the program's again; a longer name, another script and binaries stay
TEST(builder, writes_back_the_programs_of_recorded_launchers)
{
    test::temp_dir dir;
    dir.write("prefix/mkspecs/qmodule.pri", "PKG_CONFIG_EXECUTABLE = /w/work/bin/pkg-config\nQMAKE_X = /w/work/bin/pkg-config.d/x\n");
    dir.write("prefix/lib/cmake/a.cmake", "set(P \"/w/work/bin/python3\")\nset(Q \"/w/work/bin/python\")\nset(R \"/w/work/bin/m4\")\n");
    dir.write("prefix/lib/blob", std::string{"/w/work/bin/python3\0", 20});
    std::map<std::string, std::filesystem::path> programs{
        {"pkg-config", "/usr/bin/pkg-config"}, {"python", "/c/py/bin/python"}, {"python3", "/c/py/bin/python3"}};
    detail::restore_launched_programs(dir.path() / "prefix", "/w/work/bin", programs);
    EXPECT_EQ(read_file(dir.path() / "prefix/mkspecs/qmodule.pri").value_or(""), "PKG_CONFIG_EXECUTABLE = /usr/bin/pkg-config\nQMAKE_X = /w/work/bin/pkg-config.d/x\n");
    EXPECT_EQ(read_file(dir.path() / "prefix/lib/cmake/a.cmake").value_or(""), "set(P \"/c/py/bin/python3\")\nset(Q \"/c/py/bin/python\")\nset(R \"/w/work/bin/m4\")\n");
    EXPECT_EQ(read_file(dir.path() / "prefix/lib/blob").value_or(""), (std::string{"/w/work/bin/python3\0", 20}));
}

// the 32-bit programs of sandbox.log, by file name, once each, paths with spaces; refusals and a missing log give none
TEST(builder, reads_the_32_bit_programs_of_the_sandbox_log)
{
    test::temp_dir dir;
    dir.write("sandbox.log",
        "584 cmd.exe denied-open access=0x100001 \\??\\C:\\ 0xc0000022\r\n"
        "584 cmd.exe started-32-bit C:\\Program Files (x86)\\VS\\bin\\HostX86\\ARM64\\lib.exe 0x00000000\r\n"
        "590 cmd.exe started-32-bit C:\\Program Files (x86)\\VS\\bin\\HostX86\\ARM64\\lib.exe 0x00000000\r\n"
        "591 b2.exe started-32-bit C:\\Program Files (x86)\\VS\\bin\\HostX86\\ARM64\\rc.exe 0x00000000\n");
    EXPECT_EQ(detail::programs_32_bit(dir.path() / "sandbox.log"), (std::vector<std::string>{"lib.exe", "rc.exe"}));
    dir.write("refusals.log", "584 cmd.exe denied-open access=0x100001 \\??\\C:\\ 0xc0000022\r\n");
    EXPECT_TRUE(detail::programs_32_bit(dir.path() / "refusals.log").empty());
    EXPECT_TRUE(detail::programs_32_bit(dir.path() / "missing.log").empty());
}

// the exceptions of sandbox.log (decision 180): a program's name with spaces, one raised and then not handled told once, as
// unhandled; a handled one kept; other lines and a broken code left aside
TEST(builder, reads_the_exceptions_of_the_sandbox_log)
{
    test::temp_dir dir;
    dir.write("sandbox.log",
        "584 cmd.exe denied-open access=0x100001 \\??\\C:\\ 0xc0000022\r\n"
        "700 my tool.exe exception ntdll.dll+0x1a2b,KERNELBASE.dll+0x30 0xc0000008\r\n"
        "812 python.exe exception ntdll.dll+0x9f2a4,KERNELBASE.dll+0x3c1e2,python315.dll+0x1234 0xc0000008\r\n"
        "812 python.exe unhandled-exception ntdll.dll+0x9f2a4,KERNELBASE.dll+0x3c1e2,python315.dll+0x1234 0xc0000008\r\n"
        "813 cl.exe unhandled-exception 0x7ff612340000 0xzz\n");
    auto const thrown = detail::sandbox_exceptions(dir.path() / "sandbox.log");
    ASSERT_EQ(thrown.size(), 2u);
    EXPECT_EQ(thrown[0].process, "700");
    EXPECT_EQ(thrown[0].program, "my tool.exe");
    EXPECT_FALSE(thrown[0].unhandled);
    EXPECT_EQ(thrown[0].places, (std::vector<std::string>{"ntdll.dll+0x1a2b", "KERNELBASE.dll+0x30"}));
    EXPECT_EQ(thrown[1].program, "python.exe");
    EXPECT_TRUE(thrown[1].unhandled);
    EXPECT_EQ(thrown[1].code, 0xC0000008u);
    EXPECT_EQ(detail::text_of_sandbox_exceptions(thrown),
        "my tool.exe (process 700) raised the exception 0xC0000008 (STATUS_INVALID_HANDLE) at ntdll.dll+0x1a2b, called from "
        "KERNELBASE.dll+0x30\n"
        "  python.exe (process 812) was ended by the exception 0xC0000008 (STATUS_INVALID_HANDLE) at ntdll.dll+0x9f2a4, called "
        "from KERNELBASE.dll+0x3c1e2, python315.dll+0x1234");
    EXPECT_TRUE(detail::text_of_sandbox_exceptions({}).empty());
    EXPECT_TRUE(detail::sandbox_exceptions(dir.path() / "missing.log").empty());
}

#ifndef _WIN32

// the script run: an older make gets the fifo as descriptors 3 and 4 and MAKEFLAGS as it takes them
TEST(builder, runs_an_older_make_with_the_jobserver)
{
    test::temp_dir dir;
    std::filesystem::create_directories(dir.path() / "with space");
    std::filesystem::path const fifo = dir.path() / "with space" / "jobserver";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    // what make sees: MAKEFLAGS, whether descriptors 3 and 4 are the fifo (the test's process may have others there), its
    // arguments
    std::filesystem::path const fake = dir.path() / "make";
    std::ofstream{fake, std::ios::binary} << "#!/bin/sh\nprintf '%s|' \"$MAKEFLAGS\"\n"
                                             "inode() { ls -iLd \"$1\" 2>/dev/null | awk '{ print $1 }'; }\n"
                                             "fifo=$(inode \"$FIFO\")\n"
                                             "if [ \"$(inode /dev/fd/3)\" = \"$fifo\" ]; then printf 'fd3|'; fi\n"
                                             "if [ \"$(inode /dev/fd/4)\" = \"$fifo\" ]; then printf 'fd4|'; fi\n"
                                             "printf '%s|' \"$@\"\n";
    std::filesystem::path const script = dir.path() / "launcher";
    std::filesystem::path const record = dir.path() / ".undeclared";
    auto const run = [&](jobserver_protocol protocol, std::string const& makeflags, std::string const& recorded = {}) {
        std::ofstream{script, std::ios::binary} << detail::program_launcher({fake, {}, protocol, recorded, record});
        std::filesystem::permissions(fake, std::filesystem::perms::owner_all);
        std::filesystem::permissions(script, std::filesystem::perms::owner_all);
        auto exit = run_process({{path_to_utf8(script), "all", "a b"}, {{"PATH", "/usr/bin:/bin"}, {"MAKEFLAGS", makeflags}, {"FIFO", path_to_utf8(fifo)}}, dir.path(), {}, true});
        EXPECT_TRUE(exit && exit->success());
        return exit ? exit->output : std::string{};
    };
    std::string const named = "-j7 --jobserver-auth=fifo:" + path_to_utf8(fifo);
    EXPECT_EQ(run(jobserver_protocol::descriptors, named), "-j7 --jobserver-auth=3,4|fd3|fd4|all|a b|");
    EXPECT_EQ(run(jobserver_protocol::old_descriptors, named), "-j --jobserver-fds=3,4|fd3|fd4|all|a b|");
    EXPECT_EQ(run(jobserver_protocol::named, named), named + "|all|a b|");
    // a jobserver given already as descriptors (by an older make before it) stays
    EXPECT_EQ(run(jobserver_protocol::descriptors, "-j3 --jobserver-auth=3,4"), "-j3 --jobserver-auth=3,4|all|a b|");
    // the machine's make, undeclared: each call recorded
    EXPECT_FALSE(std::filesystem::exists(record));
    EXPECT_EQ(run(jobserver_protocol::descriptors, named, "make"), "-j7 --jobserver-auth=3,4|fd3|fd4|all|a b|");
    EXPECT_EQ(run(jobserver_protocol::descriptors, named, "make"), "-j7 --jobserver-auth=3,4|fd3|fd4|all|a b|");
    EXPECT_EQ(read_file(record).value_or("?"), "make\nmake\n");
}

// a program of the machine that a build runs by name without declaring it: run through the slice's script, which records the
// call, and named by a warning of install, also when the slice comes from the cache (docs/PLAN.md decision 160)
TEST_F(builder_test, tells_of_programs_of_the_machine_a_build_runs_undeclared)
{
    test::temp_dir machine;
    std::ofstream{machine.path() / "perl", std::ios::binary} << "#!/bin/sh\nexit 0\n";
    std::filesystem::permissions(machine.path() / "perl", std::filesystem::perms::owner_all);
    toolchain.env = {{"PATH", path_to_utf8(machine.path()) + ":/usr/bin:/bin"}};
    write_recipe("b", "2.0", build_lua("b", "    otok.run{ 'perl', '-e', '1' }\n"), options_of_b);
    std::string const warning = "the build of b ran programs of this machine that its recipe does not declare in [toolchains]: perl ('"
        + path_to_utf8(machine.path().generic_u8string()) + "/perl')";
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: " + warning), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("the build of a "), std::string::npos) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: " + warning), std::string::npos) << err.str();

    // one the recipe does not use (docs/PLAN.md decision 162): not found, whatever the machine has, and nothing to tell
    write_recipe("b", "2.0", build_lua("b", "    assert(not pcall(otok.run, { 'perl', '-e', '1' }))\n"), options_of_b + "[toolchains]\nperl = false\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("ran programs of this machine"), std::string::npos) << err.str();

    // a name of the list that is the toolchain's own program here (Apple's libtool, cctools' archiver): run as it is, told of
    // as nothing
    std::ofstream{machine.path() / "libtool", std::ios::binary} << "#!/bin/sh\nexit 0\n";
    std::filesystem::permissions(machine.path() / "libtool", std::filesystem::perms::owner_all);
    toolchain.own_programs = {"libtool"};
    write_recipe("b", "2.0", build_lua("b", "    otok.run{ 'libtool', '-static' }\n"), options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("ran programs of this machine"), std::string::npos) << err.str();
    toolchain.own_programs.clear();
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("does not declare in [toolchains]: libtool ('"), std::string::npos) << err.str();
}

namespace {

void write_program(std::filesystem::path const& file, std::filesystem::perms perms = std::filesystem::perms::owner_all)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary} << "#!/bin/sh\nexit 0\n";
    std::filesystem::permissions(file, perms);
}

}  // namespace

// docs/PLAN.md decision 176: the system directories leave PATH, the programs of `allowed` there become links
TEST(builder, hides_the_system_directories)
{
    test::temp_dir dir;
    std::string const sys = path_to_utf8(dir.path() / "sys");
    std::string const sbin = path_to_utf8(dir.path() / "sbin");
    std::string const own = path_to_utf8(dir.path() / "own");
    std::string const later = path_to_utf8(dir.path() / "later");
    write_program(dir.path() / "sys" / "sed");
    write_program(dir.path() / "sys" / "gcc-ar-14");
    write_program(dir.path() / "sys" / "bison");                                                    // not allowed
    write_program(dir.path() / "sys" / "tar", std::filesystem::perms::owner_read);                 // not executable
    write_program(dir.path() / "sbin" / "tar");                                                     // the first executable one
    write_program(dir.path() / "sbin" / "sed");                                                     // after sys's
    write_program(dir.path() / "own" / "grep");                                                     // a directory that stays, first
    write_program(dir.path() / "sbin" / "grep");
    write_program(dir.path() / "later" / "sh");
    std::vector<std::string> const system_dirs{sys, sbin};
    std::vector<std::string> const allowed{"sed", "grep", "tar", "sh", "gcc-*"};
    auto const visible = detail::hide_system_directories(own + ":" + sys + "/:" + sbin + "::" + later, system_dirs, allowed);
    EXPECT_EQ(visible.path, own + ":" + later);
    std::map<std::string, std::filesystem::path> const links{
        {"gcc-ar-14", std::filesystem::path{sys} / "gcc-ar-14"}, {"sed", std::filesystem::path{sys} / "sed"}, {"tar", std::filesystem::path{sbin} / "tar"}};
    EXPECT_EQ(visible.links, links);
    EXPECT_TRUE(detail::program_named("gcc-nm", allowed));
    EXPECT_FALSE(detail::program_named("gcc", allowed));
    EXPECT_FALSE(detail::program_named("seds", allowed));
}

TEST(builder, finds_hidden_programs_in_a_log)
{
    test::temp_dir dir;
    write_program(dir.path() / "bin" / "bison");
    write_program(dir.path() / "bin" / "python3");
    write_program(dir.path() / "bin" / "flex");
    write_program(dir.path() / "bin" / "m4");
    write_program(dir.path() / "bin" / "perl");
    std::vector<std::string> const system_dirs{path_to_utf8(dir.path() / "bin")};
    std::string const log = "checking for bison... no\n"
                            "/bin/sh: 1: bison: not found\r\n"
                            "bash: line 3: flex: command not found\n"
                            "env: 'python3': No such file or directory\n"
                            "make[2]: m4: No such file or directory\n"
                            "FileNotFoundError: [Errno 2] No such file or directory: 'perl'\n"
                            "sh: 1: doxygen: not found\n"                      // not on the machine
                            "cc1: fatal error: x.h: No such file or directory\n"
                            "sh: 1: bison: not found\n";
    EXPECT_EQ(detail::hidden_programs_in_log(log, system_dirs), (std::vector<std::string>{"bison", "flex", "python3", "m4", "perl"}));
}


// the messages of cmd, meson and CMake for a program not found, the program named without its extension on Windows
// (Visual Studio's CMake and Ninja left out of the slice's PATH, docs/PLAN.md decision 183)
TEST(builder, finds_hidden_programs_in_the_messages_of_windows_tools)
{
    test::temp_dir dir;
    write_program(dir.path() / "cmake" / "cmake.exe");
    write_program(dir.path() / "ninja" / "Ninja.exe");  // as CMake names it: file systems that tell cases apart
    std::vector<std::string> const hidden{path_to_utf8(dir.path() / "cmake"), path_to_utf8(dir.path() / "ninja")};
    std::string const log = "'cmake' is not recognized as an internal or external command,\r\n"
                            "operable program or batch file.\r\n"
                            "Program 'cmake' not found or not executable\n"
                            "CMake Error: CMake was unable to find a build program corresponding to \"Ninja\".  CMAKE_MAKE_PROGRAM is not set.\n"
                            "'doxygen' is not recognized as an internal or external command,\n";  // not there
    auto const found = detail::hidden_programs_in_log(log, hidden);
    ASSERT_EQ(found.size(), 2u);
    EXPECT_EQ(found[0], "cmake");
    EXPECT_EQ(found[1], "Ninja");
}
// a program of the system directories that is no base program is found by no build, whatever the machine has; a failed
// build looking for one is told why (docs/PLAN.md decision 176)
TEST_F(builder_test, hides_the_programs_of_the_system_directories)
{
    std::string hidden;
    for (char const* name : {"perl", "python3", "git", "cmake", "make"}) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(std::filesystem::path{"/usr/bin"} / name, ec)) {
            hidden = name;
            break;
        }
    }
    if (hidden.empty()) GTEST_SKIP() << "none of the programs looked for is in /usr/bin";
    toolchain.env = {{"PATH", "/usr/bin:/bin"}};
    write_recipe("b", "2.0", build_lua("b", "    otok.run{ 'sh', '-c', 'true' }\n    assert(not pcall(otok.run, { '" + hidden + "', '--version' }))\n"),
        options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("ran programs of this machine"), std::string::npos) << err.str();

    write_recipe("b", "2.0", build_lua("b", "    otok.run{ 'sh', '-c', '" + hidden + " --version' }\n"), options_of_b);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("hint: the build looked for '" + hidden + "', which this machine has but builds do not see"), std::string::npos)
        << err.str();
}

#endif

#ifdef __linux__

// Linux without bwrap in PATH: never unisolated unless asked (docs/PLAN.md decision 103)
TEST_F(builder_test, refuses_unisolated_builds)
{
    env["PATH"] = "/nowhere";
    // two slices at once, both failing alike: the error once
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\nconfigurations = [\"debug\", \"release\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\n[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    std::string const message = "builds cannot be isolated on this host: bwrap (bubblewrap) was not found in PATH\n"
                                "install bubblewrap with the system's packages ('sudo apt install bubblewrap' on Debian and Ubuntu)\n"
                                "or build without the sandbox, unisolated: --no-sandbox, OTOK_SANDBOX=0 or 'sandbox = false' in config.toml";
    EXPECT_NE(err.str().find(message), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find(message), err.str().rfind(message)) << err.str();
    ASSERT_EQ(run({"install", "--no-sandbox"}), 0) << err.str();
}

#endif

TEST(packager, defines_option_values_for_wrappers)
{
    recipe rec;
    auto const option = [&](std::string name, option_type type) { rec.options.push_back({std::move(name), type, false, "", {}, false, {}}); };
    option("no-deprecated", option_type::boolean);
    option("fast", option_type::boolean);
    option("level", option_type::integer);
    option("prefix", option_type::string);
    option("tls", option_type::enumeration);
    option("libraries", option_type::list);
    option("data-filter", option_type::file);
    option("other-filter", option_type::file);
    merged_options const values{{"no-deprecated", true}, {"fast", false}, {"level", std::int64_t{3}}, {"prefix", std::string{"a\"b\\"}},
        {"tls", std::string{"open-ssl"}}, {"libraries", std::vector<std::string>{"json", "x.y"}},
        {"data-filter", std::string{"f.json"}}, {"other-filter", std::string{}}};
    std::string text;
    for (option_define const& d : option_defines(rec, values)) text += d.name + (d.value ? "=" + *d.value : "") + "\n";
    EXPECT_EQ(text, "OTOK_OPTION_NO_DEPRECATED\nOTOK_OPTION_LEVEL=3\nOTOK_OPTION_PREFIX=\"a\\\"b\\\\\"\nOTOK_OPTION_TLS_OPEN_SSL\n"
                    "OTOK_OPTION_LIBRARIES_JSON\nOTOK_OPTION_LIBRARIES_X_Y\nOTOK_OPTION_DATA_FILTER\n");
}

TEST_F(builder_test, refuses_an_output_it_did_not_create)
{
    project.write("Other/notes.txt", "mine\n");
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\noutput = \"Other\"\n"
                               "[deps.b]\nrecipe = { path = \"recipes/b\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("was not created by otok (it has no .otok-output.toml); remove it or set another 'output'"), std::string::npos)
        << err.str();
    EXPECT_EQ(read_file(project.path() / "Other" / "notes.txt").value_or("?"), "mine\n");
    EXPECT_FALSE(std::filesystem::exists(project.path() / "Other" / "b"));

    project.write("Other/.otok-output.toml", "not toml [");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the state file of the output '"), std::string::npos) << err.str();
}

TEST_F(builder_test, gives_slices_the_share_of_jobs)
{
    // b builds alone (a needs it), so its share is every job
    env["OTOK_JOBS"] = "4";
    write_recipe("b", "2.0", build_lua("b", "    assert(slice.jobs == 4, slice.jobs)\n"), options_of_b);
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

// docs/PLAN.md decision 129: --jobs over OTOK_JOBS and config.toml
TEST_F(builder_test, takes_the_jobs_of_the_command_line)
{
    env["OTOK_JOBS"] = "4";
    write_recipe("b", "2.0", build_lua("b", "    assert(slice.jobs == 3, slice.jobs)\n"), options_of_b);
    EXPECT_EQ(run({"install", "--jobs=0"}), 1);
    EXPECT_EQ(err.str(), "error: --jobs must be a number of 1 or more, not '0'\n");
    EXPECT_EQ(run({"install", "-jmany"}), 1);
    EXPECT_EQ(err.str(), "error: --jobs must be a number of 1 or more, not 'many'\n");
    ASSERT_EQ(run({"install", "-j3"}), 0) << err.str();
}

TEST_F(builder_test, passes_the_projects_flags)
{
    // a reports what it was given in its headers, which the output copies
    write_recipe("a", "1.0",
        "function build(slice, options, deps)\n"
        "    otok.write(slice.prefix .. '/include/flags.txt', table.concat(slice.toolchain.cflags, ' ') .. '\\n' .. slice.toolchain.env.CFLAGS\n"
        "        .. '\\n' .. otok.read(otok.cmake_toolchain()))\n"
        + build_lua("a").substr(build_lua("a").find('\n') + 1),
        "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n");
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\ncflags = [\"-DT=1\"]\n"
                               "[deps.a]\nrecipe = { path = \"recipes/a\" }\ncflags = [\"-DA=\\\"x\\\"\"]\n"
                               "[deps.b]\nrecipe = { path = \"recipes/b\" }\n"
                               "[profile.p.native]\ncflags = [\"-DP=1\"]\n[profile.p.deps.a]\ncflags = [\"-DPA=1\"]\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string reported = read_file(project.path() / "Otok" / "a" / "include" / "flags.txt").value_or("?");
    EXPECT_EQ(reported.substr(0, reported.find("# the fake")), "-fake -DT=1 -DA=\"x\"\n-fake -DT=1 -DA=\"x\"\n") << reported;
    EXPECT_NE(reported.find("set(CMAKE_C_FLAGS_INIT \"-fake -DT=1 -DA=\\\"x\\\"\")\n"), std::string::npos) << reported;
    // Objective-C and assembly get them too (Mac Catalyst's -target)
    EXPECT_NE(reported.find("set(CMAKE_OBJC_FLAGS_INIT \"-fake -DT=1 -DA=\\\"x\\\"\")\n"), std::string::npos) << reported;
    EXPECT_NE(reported.find("set(CMAKE_ASM_FLAGS_INIT \"-fake -DT=1 -DA=\\\"x\\\"\")\n"), std::string::npos) << reported;
    EXPECT_NE(reported.find("set(CMAKE_${otok_lang}_FLAGS_${otok_config} \"\" CACHE STRING"), std::string::npos) << reported;

    // a profile appends; other flags are other slices
    ASSERT_EQ(run({"install", "--profile", "p"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    reported = read_file(project.path() / "Otok" / "a" / "include" / "flags.txt").value_or("?");
    EXPECT_EQ(reported.substr(0, reported.find('\n')), "-fake -DT=1 -DP=1 -DA=\"x\" -DPA=1") << reported;
}

namespace {

// A file run_process would start; it never runs, since the tests replace the version probe.
std::string write_program(std::filesystem::path const& dir, std::string const& name)
{
    std::filesystem::create_directories(dir);
#ifdef _WIN32
    std::filesystem::path const file = dir / (name + ".exe");
#else
    std::filesystem::path const file = dir / name;
#endif
    std::ofstream{file} << "#!/bin/sh\n";
#ifndef _WIN32
    std::filesystem::permissions(file, std::filesystem::perms::owner_all);
#endif
    return path_to_utf8(file.generic_u8string());
}

toolchain_requirement required(std::string const& name, std::string const& constraint = "", std::vector<std::string> targets = {})
{
    toolchain_requirement r;
    r.name = name;
    if (!constraint.empty()) r.version = *version_constraint::parse(constraint);
    r.targets = std::move(targets);
    return r;
}

}

TEST(toolchains, reads_versions)
{
    using detail::dotted_version_in;
    EXPECT_EQ(dotted_version_in("cmake version 3.31.6\n\nCMake suite maintained and supported by Kitware"), "3.31.6");
    EXPECT_EQ(dotted_version_in("go version go1.22.3 darwin/arm64\n"), "1.22.3");
    EXPECT_EQ(dotted_version_in("\nThis is perl 5, version 34, subversion 1 (v5.34.1) built for darwin"), "5.34.1");
    EXPECT_EQ(dotted_version_in("NASM version 2.16.03 compiled on Apr 18 2024\n"), "2.16.03");
    EXPECT_EQ(dotted_version_in("Python 3.12.1.\n"), "3.12.1");
    EXPECT_EQ(dotted_version_in("1.13.2\n"), "1.13.2");
    EXPECT_EQ(dotted_version_in("version 5, release 7"), std::nullopt);
}

TEST(toolchains, finds_programs)
{
    test::temp_dir dir;
    std::filesystem::path const target = dir.path() / "target", own = dir.path() / "otok";
    std::string const make = write_program(target, "make"), apple_libtool = write_program(target, "libtool");
    std::string const old_cmake = write_program(target, "cmake");
    std::string const gmake = write_program(own, "gmake");
    write_program(own, "cmake");
    std::map<std::string, std::string> const outputs{{"target/make", "GNU Make 3.81\n"}, {"otok/gmake", "GNU Make 4.4.1\n"},
        {"target/libtool", "Apple Inc. version cctools-1010.6\n"}, {"target/cmake", "cmake version 3.22.1\n"},
        {"otok/cmake", "cmake version 3.31.6\n"}, {"otok/glibtool", "glibtool (GNU libtool) 2.5.4\n"}};
    int probes = 0;
    toolchain_finder finder{path_to_utf8(own), [&](std::filesystem::path const& program, std::vector<std::string> const&) -> result<std::string> {
        ++probes;
        auto const it = outputs.find(path_to_utf8(program.parent_path().filename()) + "/" + path_to_utf8(program.stem()));
        if (it == outputs.end()) return fail("unknown");
        return it->second;
    }};
    std::string const target_path = path_to_utf8(target);

    // gmake before make; the target's PATH before otok's
    auto found = finder.find(required("make"), target_path);
    ASSERT_TRUE(found.has_value()) << found.error().message;
    EXPECT_EQ(path_to_utf8(found->program.generic_u8string()), gmake);
    EXPECT_EQ(found->version, "4.4.1");
    found = finder.find(required("cmake"), target_path);
    ASSERT_TRUE(found.has_value()) << found.error().message;
    EXPECT_EQ(path_to_utf8(found->program.generic_u8string()), old_cmake);
    EXPECT_EQ(found->version, "3.22.1");

    // nothing fits: what was found
    found = finder.find(required("make", ">= 5"), target_path);
    ASSERT_FALSE(found.has_value());
    EXPECT_EQ(found.error().message, "found 4.4.1 at '" + gmake + "'; found 3.81 at '" + make + "'");
    found = finder.find(required("cmake", ">= 3.25"), target_path);
    ASSERT_FALSE(found.has_value());
    EXPECT_EQ(found.error().message, "found 3.22.1 at '" + old_cmake + "'");
    found = finder.find(required("libtool"), target_path);
    ASSERT_FALSE(found.has_value());
    EXPECT_EQ(found.error().message, "'" + apple_libtool + "' is not GNU libtool");
    std::string const glibtool = write_program(own, "glibtool");
    found = finder.find(required("libtool"), target_path);
    ASSERT_TRUE(found.has_value()) << found.error().message;
    EXPECT_EQ(path_to_utf8(found->program.generic_u8string()), glibtool);
    found = finder.find(required("ninja"), target_path);
    ASSERT_FALSE(found.has_value());
    EXPECT_EQ(found.error().message, "not found in PATH");
    EXPECT_EQ(probes, 5);  // each program once: gmake, the first cmake, make, libtool, glibtool
}

TEST(toolchains, checks_rust_targets)
{
    test::temp_dir dir;
    std::string const rustc = write_program(dir.path(), "rustc");
    write_program(dir.path(), "rustup");
    toolchain_finder finder{"", [](std::filesystem::path const& program, std::vector<std::string> const& arguments) -> result<std::string> {
        if (program.stem() == "rustc") return std::string{"rustc 1.80.0 (051478957 2024-07-21)\n"};
        if (arguments != std::vector<std::string>{"target", "list", "--installed"}) return fail("unexpected");
        return std::string{"aarch64-apple-ios\nx86_64-apple-darwin\n"};
    }};
    std::string const path = path_to_utf8(dir.path());
    auto found = finder.find(required("rust", ">= 1.80", {"aarch64-apple-ios"}), path);
    ASSERT_TRUE(found.has_value()) << found.error().message;
    EXPECT_EQ(found->version, "1.80.0");
    found = finder.find(required("rust", ">= 1.80", {"aarch64-apple-ios", "aarch64-apple-ios-sim", "x86_64-apple-darwin"}), path);
    ASSERT_FALSE(found.has_value());
    EXPECT_EQ(found.error().message, "found 1.80.0 at '" + rustc + "', but the targets 'aarch64-apple-ios-sim' are not installed (rustup target add)");
}

TEST_F(builder_test, checks_toolchains)
{
    std::string const dependency = "[deps.b]\nversion = \">= 1\"\ndefault-recipe = \"p/b\"\n";
    test::temp_dir tools;
    std::string const cmake = write_program(tools.path(), "cmake");
    write_program(tools.path(), "ninja");
    toolchain.tools = path_to_utf8(tools.path());
    versions = {{"cmake", "cmake version 3.31.6\n"}, {"ninja", "1.12.1\n"}};

    // every problem at once, before anything is fetched
    write_recipe("a", "1.0", build_lua("a"), dependency + "[toolchains]\nmeson = \">= 1.5\"\n");
    write_recipe("b", "2.0", build_lua("b"), options_of_b + "[toolchains]\ncmake = \">= 4.0\"\nninja = \">= 1.10\"\n");
    EXPECT_EQ(run({"install"}), 1);
    std::string const e = err.str();
    EXPECT_NE(e.find("error: toolchain 'meson' (>= 1.5), needed by 'a': not found in PATH\n"), std::string::npos) << e;
    EXPECT_NE(e.find("error: toolchain 'cmake' (>= 4.0), needed by 'b': found 3.31.6 at '" + cmake + "'\n"), std::string::npos) << e;
    EXPECT_EQ(e.find("'ninja'"), std::string::npos) << e;
    EXPECT_EQ(out.str().find("inputs in the cache"), std::string::npos) << out.str();

    // the chosen programs: slice.toolchains, PATH, the key
    std::string const dir = path_to_utf8(tools.path());
    write_recipe("a", "1.0", build_lua("a"), dependency);
    write_recipe("b", "2.0",
        build_lua("b", "    assert(slice.toolchains.cmake == [[" + cmake + "]], slice.toolchains.cmake)\n"
                       "    assert(slice.toolchain.env.PATH:find([[" + dir + "]], 1, true), slice.toolchain.env.PATH)\n"),
        options_of_b + "[toolchains]\ncmake = \">= 3.20\"\nninja = \">= 1.10\"\n");
#ifdef _WIN32
    // programs found installed where the AppContainer cannot read: known when the slice starts, refused then, and built
    // once opened (docs/PLAN.md decision 109)
    EXPECT_EQ(run({"install"}), 1);
    std::string const refused = "error: b 2.0 for native-" + machine_arch() + ": the sandbox cannot read what the builds need";
    EXPECT_NE(err.str().find(refused), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("  '" + path_to_utf8(std::filesystem::canonical(tools.path())) + "', for the toolchain 'cmake' ('"), std::string::npos)
        << err.str();
    EXPECT_EQ(err.str().find("the end of the log"), std::string::npos) << err.str();
    sandbox_spec opened;
    opened.readable = {std::filesystem::canonical(tools.path())};
    ASSERT_TRUE(grant_sandbox_access(find_host_sandbox({}), opened));
#endif
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::filesystem::path entry;
    for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
        if (d.is_directory()) entry = d.path();
    }
    std::string const key = read_file(entry / "key.txt").value_or("?");
    EXPECT_NE(key.find("toolchains.cmake = 3.31.6\ntoolchains.ninja = 1.12.1\n"), std::string::npos) << key;

    // a new version of a tool rebuilds what it built and what depends on that
    versions["cmake"] = "cmake version 3.31.7\n";
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (0 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(entries(slices_of("b", "2.0")), 2u);

    // a toolchain of other targets is not looked for: `os` in its `when` (recipe-toml.md 13)
    write_recipe("a", "1.0", build_lua("a"), dependency + "[toolchains]\nmeson = { version = \">= 1.5\", when = { os = [\"windows\"] } }\n");
    EXPECT_EQ(run({"install"}), 0) << err.str();
    write_recipe("a", "1.0", build_lua("a"), dependency + "[toolchains]\nmeson = { version = \">= 1.5\", when = { os = [\"native\"] } }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("error: toolchain 'meson' (>= 1.5), needed by 'a': not found in PATH\n"), std::string::npos) << err.str();
}

TEST(toolchains, reads_the_version_of_gn)
{
    EXPECT_EQ(detail::integer_version_in("2257 (fde0b7b)\n"), "2257");
    EXPECT_EQ(detail::integer_version_in("gn\n"), std::nullopt);
}

TEST_F(builder_test, toolchains_built_by_recipes)
{
    // recipe-toml.md 13.1: the recipe of a toolchain builds its program in the tool slice, before the recipe that needs it
    std::string const ninja_lua = "function build(slice)\n    assert(slice.is_tool)\n    otok.write(slice.prefix .. '/bin/ninja.exe', 'ninja')\n"
        "    otok.write(slice.prefix .. '/lib/libninja.a', '!<arch>\\n')\n"
        "    return { libraries = { ninja = slice.prefix .. '/lib/libninja.a' }, headers = slice.prefix, programs = { PROGRAMS } }\nend\n";
    auto const ninja_returning = [&](std::string const& programs) {
        std::string lua = ninja_lua;
        lua.replace(lua.find("PROGRAMS"), 8, programs);
        write_recipe("ninja", "1.13.1", lua, "[tool]\nprograms = [\"ninja\"]\n");
    };
    ninja_returning("ninja = slice.prefix .. '/bin/ninja.exe'");
    // the recipe's program
    write_recipe("b", "2.0",
        build_lua("b", "    local ninja = slice.toolchains.ninja:gsub('\\\\', '/')\n"
                       "    assert(ninja:find('/bin/ninja.exe', 1, true), ninja)\n"
                       "    assert(deps.tools.ninja == nil)\n"),
        options_of_b + "[toolchains]\nninja = { version = \">= 1.10\", default-recipe = \"p/ninja\" }\n");
    project.write("otok.toml", manifest + "[tool-deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_LT(e.find("building tool ninja 1.13.1"), e.find("building b 2.0 for")) << e;
    EXPECT_EQ(probes, 0);  // nothing looked for
    auto const keys_of_b = [&] {
        std::vector<std::string> keys;
        for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
            if (d.is_directory()) keys.push_back(read_file(d.path() / "key.txt").value_or("?"));
        }
        return keys;
    };
    auto keys = keys_of_b();
    ASSERT_EQ(keys.size(), 1u);
    EXPECT_NE(keys[0].find("tool.ninja = "), std::string::npos) << keys[0];
    EXPECT_EQ(keys[0].find("toolchains.ninja"), std::string::npos) << keys[0];
    // `*/cc` of the project (the target's default), the machine's system in the key (cache-key.md 3)
    EXPECT_NE(keys[0].find("environment = " + machine_environment("").system + "/cc\n"), std::string::npos) << keys[0];
    // the tool slice is built in the machine's tool environment (otok-toml.md 3, 7)
    for (auto const& d : std::filesystem::directory_iterator{slices_of("ninja", "1.13.1")}) {
        if (!d.is_directory()) continue;
        std::string const key = read_file(d.path() / "key.txt").value_or("?");
        std::string const tools = otok::manifest{}.tool_environment(test::native_info()).text();
        EXPECT_NE(key.find("environment = " + tools + "\n"), std::string::npos) << key;
    }
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("[[tool-package]]\nlibrary = \"ninja\""), std::string::npos) << lock;

    // what the tool recipe returns is checked
    ninja_returning("other = slice.prefix .. '/bin/ninja.exe'");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned the program 'other', which [tool] programs does not name"), std::string::npos) << err.str();
}

// recipe-toml.md 9.1, 13: a toolchain for some architectures or environments only, which the builder decides per slice
TEST_F(builder_test, toolchains_of_some_slices)
{
    write_recipe("ninja", "1.13.1",
        "function build(slice)\n    otok.write(slice.prefix .. '/bin/ninja.exe', 'ninja')\n"
        "    otok.write(slice.prefix .. '/lib/libninja.a', '!<arch>\\n')\n"
        "    return { libraries = { ninja = slice.prefix .. '/lib/libninja.a' }, headers = slice.prefix,\n"
        "        programs = { ninja = slice.prefix .. '/bin/ninja.exe' } }\nend\n",
        "[tool]\nprograms = [\"ninja\"]\n");
    std::string const arch = test::native_info().platforms[0].architectures[0];
    auto const b_with = [&](std::string const& when, std::string const& check) {
        write_recipe("b", "2.0", build_lua("b", check),
            options_of_b + "[toolchains]\nninja = { version = \">= 1.10\", default-recipe = \"p/ninja\", when = " + when + " }\n");
    };
    project.write("otok.toml", manifest + "[tool-deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n");
    auto const key_of_b = [&] {
        std::string key;
        for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
            if (d.is_directory()) key = read_file(d.path() / "key.txt").value_or("?");
        }
        return key;
    };

    // the slice's architecture, in an environment of the slice
    b_with("{ arch = [\"" + arch + "\"], environment = [\"*/cc\"] }", "    assert(slice.toolchains.ninja ~= nil)\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(key_of_b().find("tool.ninja = "), std::string::npos) << key_of_b();

    // another environment, which the resolver knows too: no program, nothing in the key
    std::filesystem::remove_all(slices_of("b", "2.0"));
    b_with("{ environment = [\"*/msvc\"] }", "    assert(slice.toolchains.ninja == nil)\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(key_of_b().find("tool.ninja"), std::string::npos) << key_of_b();
}

// recipe-toml.md 13.2: a program of a dependency, built by its recipe for the build machine where slice.is_tool holds
TEST_F(builder_test, programs_of_a_dependency)
{
    write_recipe("gen", "1.0",
        "function build(slice)\n    otok.write(slice.prefix .. '/lib/libgen.a', '!<arch>\\n')\n"
        "    local out = { libraries = { gen = slice.prefix .. '/lib/libgen.a' }, headers = slice.prefix }\n"
        "    if slice.is_tool then\n        otok.write(slice.prefix .. '/bin/genc.exe', 'genc')\n"
        "        out.programs = { genc = slice.prefix .. '/bin/genc.exe' }\n    end\n    return out\nend\n",
        "[tool]\nprograms = [\"genc\"]\n");
    write_recipe("b", "2.0",
        build_lua("b", "    local genc = slice.toolchains.genc:gsub('\\\\', '/')\n"
                       "    assert(genc:find('/bin/genc.exe', 1, true), genc)\n"
                       "    assert(deps.gen ~= nil and deps.tools.gen == nil)\n"),
        options_of_b + "[deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\ntoolchains = [\"genc\"]\n");
    // the project's recipe of the dependency is the tool's too
    project.write("otok.toml", manifest + "[deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_LT(e.find("building tool gen 1.0"), e.find("building b 2.0 for")) << e;
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("tool-dependencies = [\"gen@1.0\"]"), std::string::npos) << lock;
    EXPECT_NE(lock.find("[[tool-package]]\nlibrary = \"gen\""), std::string::npos) << lock;
}

TEST_F(builder_test, toolchains_that_are_scripts_run_under_their_interpreter)
{
    // docs/PLAN.md decision 70: "meson" is a script its recipe runs with the toolchain python, which a recipe builds too;
    // the child program plays the interpreter
    std::string const interpreter = read_file(path_from_utf8(OTOK_TEST_CHILD)).value_or("");
    ASSERT_FALSE(interpreter.empty());
    std::filesystem::path const archive = upstream.path() / "python-1.0.tar.gz";
    test::write_tar_gz(archive, {{"python-1.0/python.exe", interpreter}, {"python-1.0/LICENSE", "PSF\n"}});
    urls["python"] = file_url(archive);
    hashes["python"] = sha256_file(archive).value_or("?");
    std::filesystem::path const meson_archive = upstream.path() / "meson-1.0.tar.gz";
    test::write_tar_gz(meson_archive, {{"meson-1.0/meson.py", "# meson\n"}, {"meson-1.0/LICENSE", "Apache\n"}});
    urls["meson"] = file_url(meson_archive);
    hashes["meson"] = sha256_file(meson_archive).value_or("?");

    auto const tool_recipe = [&](std::string const& library, std::string const& version, std::string const& script, std::string const& extra) {
        std::string const dir = "recipes/" + library + "/";
        project.write(dir + "recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"" + library + "\"\nname = \"" + library + "\"\nversion = \"" + version
            + "\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\ndescription = \"Test.\"\n"
            + "[source]\nurl = \"" + urls[library] + "\"\nsha256 = \"" + hashes[library] + "\"\n"
            + "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"" + library + "\"]\n" + extra);
        project.write(dir + "build.lua", script);
    };
    tool_recipe("python", "3.14.10",
        "function build(slice)\n    otok.copy(slice.source .. '/python.exe', slice.prefix .. '/bin/python.exe')\n"
        "    return { programs = { python = slice.prefix .. '/bin/python.exe' } }\nend\n", "");
    auto const meson_with = [&](std::string const& interpreter_name) {
        tool_recipe("meson", "1.9.0",
            "function build(slice)\n    otok.copy(slice.source .. '/meson.py', slice.prefix .. '/meson.py')\n"
            "    return { programs = { meson = { script = slice.prefix .. '/meson.py', interpreter = '" + interpreter_name + "' } } }\nend\n",
            "[toolchains]\npython = { default-recipe = \"p/python\" }\n");
    };
    meson_with("python");
    write_recipe("b", "2.0",
        build_lua("b", "    local out = otok.run({ slice.toolchains.meson, 'args', 'setup' }, { capture = true })\n"
                       "    assert(out == 'script meson.py\\nsetup\\n', out)\n"),
        options_of_b + "[toolchains]\nmeson = { default-recipe = \"p/meson\" }\n");
    project.write("otok.toml", manifest + "[tool-deps.meson]\nrecipe = { path = \"recipes/meson\" }\n"
        "[tool-deps.python]\nrecipe = { path = \"recipes/python\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_LT(e.find("building tool python"), e.find("building tool meson")) << e;
    EXPECT_LT(e.find("building tool meson"), e.find("building b 2.0 for")) << e;

    // a library built again with meson from the cache: the slices of meson's tools were not needed by the plan, the
    // interpreter is taken from the cache when the library comes to the script (cache.md 12.2)
    write_recipe("b", "2.0",
        build_lua("b", "    local out = otok.run({ slice.toolchains.meson, 'args', 'setup' }, { capture = true })\n"
                       "    assert(out == 'script meson.py\\nsetup\\n', out)\n    -- built again\n"),
        options_of_b + "[toolchains]\nmeson = { default-recipe = \"p/meson\" }\n");
    err.str("");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const again = err.str();
    EXPECT_NE(again.find("tool meson 1.9.0 "), std::string::npos) << again;
    EXPECT_EQ(again.find("building tool"), std::string::npos) << again;
    EXPECT_NE(again.find("building b 2.0 for"), std::string::npos) << again;

    // the interpreter is a toolchain of the tool recipe
    meson_with("perl");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the program 'meson' runs under 'perl', which is not a toolchain of this build"), std::string::npos) << err.str();
}

// recipe-toml.md 3.1, docs/PLAN.md decision 188: the programs of a tool package are those whose condition holds
TEST_F(builder_test, programs_with_conditions)
{
    // a library that is a tool too, a tool dependency of b that takes no program of it
    std::string const option = "[options.angel]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n";
    auto const ninja = [&](std::string const& returned, std::string const& programs) {
        write_recipe("ninja", "1.13.1",
            "function build(slice, options)\n    otok.write(slice.prefix .. '/lib/libninja.a', '!<arch>\\n')\n"
            "    otok.write(slice.prefix .. '/bin/p.exe', 'p')\n    local p = slice.prefix .. '/bin/p.exe'\n"
            "    return { libraries = { ninja = slice.prefix .. '/lib/libninja.a' }, headers = slice.prefix, programs = " + returned + " }\nend\n",
            option + "[tool]\nprograms = " + programs + "\n");
    };
    write_recipe("b", "2.0", build_lua("b"), options_of_b + "[tool-deps.ninja]\nversion = \">= 1\"\ndefault-recipe = \"p/ninja\"\n");
    std::string const tool = manifest + "[tool-deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n";
    std::string const conditional = "[{ program = \"angel\", when = { option = \"angel\" } }]";

    // the option off: nothing to return, and the program refused
    project.write("otok.toml", tool);
    ninja("{}", conditional);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building tool ninja 1.13.1"), std::string::npos) << err.str();
    ninja("{ angel = p }", conditional);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned the program 'angel', which [tool] programs has only when option angel"), std::string::npos) << err.str();

    // one without a condition beside it is still required
    ninja("{}", "[\"gen\", { program = \"angel\", when = { option = \"angel\" } }]");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned no program 'gen' of [tool] programs"), std::string::npos) << err.str();

    // on: required
    project.write("otok.toml", tool + "options = { angel = true }\n");
    ninja("{ angel = options.angel and p or nil }", conditional);
    ASSERT_EQ(run({"install"}), 0) << err.str();
    ninja("{}", conditional);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("build returned no program 'angel' of [tool] programs"), std::string::npos) << err.str();

    // delivered with `true`: the programs that hold alone
    project.write("otok.toml", tool + "deliver = true\n");
    ninja("{ gen = p }", "[\"gen\", { program = \"angel\", when = { option = \"angel\" } }]");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const delivered = read_file(project.path() / "Otok" / "tools" / "otok-tools.toml").value_or("?");
    EXPECT_NE(delivered.find("[programs.\"ninja\"]\n\"gen\" = "), std::string::npos) << delivered;
    EXPECT_EQ(delivered.find("angel"), std::string::npos) << delivered;
}

// a tool recipe of programs only, none of which holds: an empty package, refused before anything is built
TEST_F(builder_test, a_tool_recipe_needs_a_program_that_holds)
{
    project.write("recipes/ninja/recipe.toml",
        "[recipe]\napi = 1\nlibrary = \"ninja\"\nname = \"ninja\"\nversion = \"1.13.1\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\n"
        "description = \"Test.\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
        "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[options.angel]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n"
        "[tool]\nprograms = [{ program = \"angel\", when = { option = \"angel\" } }]\n");
    project.write("recipes/ninja/build.lua", "function build(slice)\n    otok.write(slice.prefix .. '/bin/a.exe', 'a')\n"
        "    return { programs = { angel = slice.prefix .. '/bin/a.exe' } }\nend\n");
    std::string const project_text = "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n[tool-deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n";
    tool_roots = true;
    project.write("otok.toml", project_text);
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("the tool ninja 1.13.1 builds no program with these options, and its recipe has no products: it builds 'angel' when option "
        "angel ([tool-deps.ninja] options)"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("building tool"), std::string::npos) << err.str();
    project.write("otok.toml", project_text + "options = { angel = true }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
}

// otok publish of a tool recipe whose check turns on the program with a condition (recipe-toml.md 14)
TEST_F(builder_test, publishes_a_program_with_a_condition)
{
    auto git = find_git(current_environment());
    if (!git) GTEST_SKIP() << "git is not in PATH";
    auto const git_in = [&](std::filesystem::path const& dir, std::vector<std::string> args) {
        std::vector<std::string> full{"-c", "user.name=otok test", "-c", "user.email=test@otok.invalid", "-c", "core.autocrlf=false"};
        full.insert(full.end(), args.begin(), args.end());
        auto done = run_git(*git, full, dir, upstream.path() / "setup.log", true);
        EXPECT_TRUE(done.has_value()) << (done ? "" : done.error().message);
    };
    std::string const programs = "programs = [\"ninja\", { program = \"angel\", when = { option = \"angel\" } }]\n";
    project.write("recipes/ninja/recipe.toml",
        "[recipe]\napi = 1\nlibrary = \"ninja\"\nname = \"ninja\"\nversion = \"1.13.1\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\n"
        "description = \"Test.\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
        "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"" + machine_environment("").system + "/cc\"]\n[options.angel]\ntype = \"bool\"\ndefault = false\ndoc = \"d\"\n"
        "[tool]\n" + programs + "[[publish.check]]\noptions = { angel = true }\n");
    auto const build = [&](std::string const& angel) {
        project.write("recipes/ninja/build.lua", "function build(slice, options)\n    local p = slice.prefix .. '/bin/p.exe'\n    otok.write(p, 'p')\n"
            "    return { programs = { ninja = p, angel = " + angel + " } }\nend\n");
        git_in(project.path(), {"add", "."});
        git_in(project.path(), {"commit", "-q", "-m", "recipe"});
    };
    git_in(project.path(), {"init", "-q"});
    git_in(project.path(), {"remote", "add", "origin", file_url(project.path())});
    upstream.write("index/index.toml", "format = 1\n");
    std::filesystem::path const index = upstream.path() / "index";
    git_in(index, {"init", "-q"});
    git_in(index, {"config", "user.name", "otok test"});
    git_in(index, {"config", "user.email", "test@otok.invalid"});
    git_in(index, {"add", "."});
    git_in(index, {"commit", "-q", "-m", "index"});
    std::vector<std::string> const publish{"publish", "--index", path_to_utf8(index), "--publisher", "p", "--no-push", "recipes/ninja"};

    // a script that forgets the program: found by the check
    build("nil");
    EXPECT_EQ(run(publish), 1);
    EXPECT_NE(err.str().find("build returned no program 'angel' of [tool] programs"), std::string::npos) << err.str();
    build("options.angel and p or nil");
    ASSERT_EQ(run(publish), 0) << err.str();
    EXPECT_NE(out.str().find("with {angel = true}"), std::string::npos) << out.str();
    // the condition is in the entry
    diagnostics d;
    std::string const entry = read_file(index / "recipes" / "p" / "ninja" / "native" / "1.13.1-r1.toml").value_or("");
    target_info const* const native[] = {&test::native_info()};
    auto const e = parse_index_entry(entry, "entry", native, d);
    ASSERT_TRUE(e.has_value()) << entry;
    ASSERT_EQ(e->projection.programs.size(), 2u);
    ASSERT_TRUE(e->projection.programs[1].when.has_value()) << entry;
    EXPECT_EQ(e->projection.programs[1].when->option, "angel");
}

TEST_F(builder_test, a_tool_recipe_without_products_is_no_dependency)
{
    project.write("recipes/ninja/recipe.toml",
        "[recipe]\napi = 1\nlibrary = \"ninja\"\nname = \"ninja\"\nversion = \"1.13.1\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\n"
        "description = \"Test.\"\n[source]\nurl = \"" + urls["ninja"] + "\"\nsha256 = \"" + hashes["ninja"] + "\"\n"
        "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"ninja\"]\n");
    project.write("recipes/ninja/build.lua", "function build(slice)\n    return { programs = {} }\nend\n");
    project.write("otok.toml", manifest + "[deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n");
    EXPECT_EQ(run({"install"}), 1);
    EXPECT_NE(err.str().find("ninja: a tool recipe without products can only be a tool dependency"), std::string::npos) << err.str();
}

// the project otok publish builds a tool recipe with (docs/PLAN.md decision 78): the recipe in [tool-deps], built as a
// root in the tool slice with the tool dependencies of its own; without tool_roots nothing uses it
TEST_F(builder_test, builds_tool_dependencies_as_roots)
{
    std::filesystem::path const archive = upstream.path() / "python-1.0.tar.gz";
    test::write_tar_gz(archive, {{"python-1.0/python.c", "int python;\n"}, {"python-1.0/LICENSE", "PSF\n"}});
    urls["python"] = file_url(archive);
    hashes["python"] = sha256_file(archive).value_or("?");
    auto const tool_recipe = [&](std::string const& library, std::string const& version, std::string const& extra) {
        project.write("recipes/" + library + "/recipe.toml",
            "[recipe]\napi = 1\nlibrary = \"" + library + "\"\nname = \"" + library + "\"\nversion = \"" + version
            + "\"\nrevision = 1\nlicense = \"MIT\"\nlicense-files = [\"LICENSE\"]\ndescription = \"Test.\"\n"
            + "[source]\nurl = \"" + urls[library] + "\"\nsha256 = \"" + hashes[library] + "\"\n"
            + "[platforms]\nsupported = [\"native\"]\nbuild-on = [\"*/cc\"]\n[tool]\nprograms = [\"" + library + "\"]\n" + extra);
    };
    tool_recipe("ninja", "1.13.1", "[toolchains]\npython = { default-recipe = \"p/python\" }\n");
    project.write("recipes/ninja/build.lua", "function build(slice)\n    assert(slice.is_tool)\n    assert(slice.toolchains.python)\n"
        "    otok.write(slice.prefix .. '/bin/ninja.exe', 'ninja')\n    return { programs = { ninja = slice.prefix .. '/bin/ninja.exe' } }\nend\n");
    tool_recipe("python", "1.0", "");
    project.write("recipes/python/build.lua",
        "function build(slice)\n    otok.write(slice.prefix .. '/bin/python.exe', 'python')\n"
        "    return { programs = { python = slice.prefix .. '/bin/python.exe' } }\nend\n");
    project.write("otok.toml", "[otok]\nformat = 1\n[native]\nplatforms = [\"native\"]\n"
        "[tool-deps.ninja]\nrecipe = { path = \"recipes/ninja\" }\n[tool-deps.python]\nrecipe = { path = \"recipes/python\" }\n");

    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("[tool-deps.ninja] is not used"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("building tool"), std::string::npos) << err.str();

    tool_roots = true;
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_EQ(e.find("is not used"), std::string::npos) << e;
    EXPECT_LT(e.find("building tool python 1.0"), e.find("building tool ninja 1.13.1")) << e;
    EXPECT_EQ(entries(slices_of("ninja", "1.13.1")), 1u);
    std::string const lock = read_file(project.path() / "otok.lock").value_or("?");
    EXPECT_NE(lock.find("[[tool-package]]\nlibrary = \"ninja\""), std::string::npos) << lock;

    // a tool recipe that does not build its programs fails as in any build
    project.write("recipes/ninja/build.lua", "function build(slice)\n    return { programs = {} }\nend\n");
    EXPECT_EQ(run({"install"}), 1);
}

TEST(meson, writes_machine_files)
{
    slice_toolchain t;
    t.cc = "/x/clang";
    t.cxx = "/x/clang++";
    t.ar = "/x/ar";
    t.cflags = {"-target", "arm64-apple-ios16.0", "-DA='1' "};  // a quote: in '''…''', which cannot end with one
    t.cxxflags = {"-std=c++20"};
    t.ldflags = {"-Wl,-x"};
    std::map<std::string, std::string> const host{{"system", "darwin"}, {"subsystem", "ios"}, {"kernel", "xnu"}, {"cpu_family", "aarch64"},
        {"cpu", "arm64"}, {"endian", "little"}};
    EXPECT_EQ(meson_machine_file(t, host, "/y/pkg-config").value_or("?"),
        "# Generated by otok: the meson cross file of the slice.\n"
        "[binaries]\n"
        "c = '/x/clang'\n"
        "cpp = '/x/clang++'\n"
        "objc = '/x/clang'\n"
        "objcpp = '/x/clang++'\n"
        "ar = '/x/ar'\n"
        "pkg-config = '/y/pkg-config'\n"
        "\n[built-in options]\n"
        "c_args = ['-target', 'arm64-apple-ios16.0', '''-DA='1' ''']\n"
        "cpp_args = ['-std=c++20']\n"
        "objc_args = ['-target', 'arm64-apple-ios16.0', '''-DA='1' ''']\n"
        "objcpp_args = ['-std=c++20']\n"
        "c_link_args = ['-Wl,-x']\n"
        "cpp_link_args = ['-Wl,-x']\n"
        "objc_link_args = ['-Wl,-x']\n"
        "objcpp_link_args = ['-Wl,-x']\n"
        "\n[properties]\nneeds_exe_wrapper = true\n"
        "\n[host_machine]\n"
        "cpu = 'arm64'\ncpu_family = 'aarch64'\nendian = 'little'\nkernel = 'xnu'\nsubsystem = 'ios'\nsystem = 'darwin'\n");

    // not cross-compiled: a native file; Windows paths as they are: meson's machine files know no escapes
    t.cc = "C:\\VS\\cl.exe";
    t.cxx = t.cc;
    t.ar = "C:\\VS\\lib.exe";
    t.cflags = {"/O2"};
    t.cxxflags = {"/O2"};
    t.ldflags = {};
    EXPECT_EQ(meson_machine_file(t, {}, "O:\\builds\\pkgconf.exe").value_or("?"),
        "# Generated by otok: the meson native file of the slice.\n"
        "[binaries]\n"
        "c = 'C:\\VS\\cl.exe'\n"
        "cpp = 'C:\\VS\\cl.exe'\n"
        "ar = 'C:\\VS\\lib.exe'\n"
        "pkg-config = 'O:\\builds\\pkgconf.exe'\n"
        "\n[built-in options]\n"
        "c_args = ['/O2']\n"
        "cpp_args = ['/O2']\n"
        "c_link_args = []\n"
        "cpp_link_args = []\n");

    // ELF shared objects find the libraries of their slice beside themselves (docs/PLAN.md decision 42)
    t.rpath = "$ORIGIN";
    std::string const elf = meson_machine_file(t, {}, "").value_or("?");
    EXPECT_NE(elf.find("c_link_args = ['-Wl,-rpath,$ORIGIN']\ncpp_link_args = ['-Wl,-rpath,$ORIGIN']\n"), std::string::npos) << elf;

    // a target's own: the compiler with its arguments instead of the toolchain's, the linker and the resource compiler
    // (clang-cl with its --target, lld-link, llvm-rc)
    t.rpath.clear();
    std::string const windows = meson_machine_file(t, {}, "", {{"c", {"/l/clang-cl", "--target=aarch64-pc-windows-msvc"}}, {"c_ld", {"/l/lld-link"}},
        {"windres", {"/l/llvm-rc"}}}).value_or("?");
    EXPECT_EQ(windows.substr(0, windows.find("\n[built-in options]")),
        "# Generated by otok: the meson native file of the slice.\n"
        "[binaries]\n"
        "cpp = 'C:\\VS\\cl.exe'\n"
        "ar = 'C:\\VS\\lib.exe'\n"
        "c = ['/l/clang-cl', '--target=aarch64-pc-windows-msvc']\n"
        "c_ld = '/l/lld-link'\n"
        "windres = '/l/llvm-rc'\n");

    // what neither '…' nor '''…''' holds: refused, naming it
    for (std::string const flag : {"-DA='C:\\x'", "-DA='1'", "-DA='''x"}) {
        t.cflags = {flag};
        auto refused = meson_machine_file(t, {}, "");
        ASSERT_FALSE(refused) << flag;
        EXPECT_EQ(refused.error().message, "a meson machine file cannot hold '" + flag
            + "': it has a single quote and a backslash, ends with a quote or holds three of them");
    }
}

// otok publish (docs/PLAN.md decision 46): the recipes of a checkout built from its remote, each in a
// project of its own whose dependencies come from the index, then committed and pushed to the index.
TEST_F(builder_test, publishes_what_it_built)
{
    auto git = find_git(current_environment());
    if (!git) GTEST_SKIP() << "git is not in PATH";
    auto const git_in = [&](std::filesystem::path const& dir, std::vector<std::string> args) {
        std::vector<std::string> full{"-c", "user.name=otok test", "-c", "user.email=test@otok.invalid", "-c", "core.autocrlf=false"};
        full.insert(full.end(), args.begin(), args.end());
        auto done = run_git(*git, full, dir, upstream.path() / "setup.log", true);
        EXPECT_TRUE(done.has_value()) << (done ? "" : done.error().message);
        return done.value_or("");
    };
    write_recipe("b", "2.0", build_lua("b"), options_of_b + "[[publish.check]]\noptions = { level = 2 }\n");
    // the project is a checkout of the recipes, which is its own remote
    git_in(project.path(), {"init", "-q"});
    git_in(project.path(), {"add", "."});
    git_in(project.path(), {"commit", "-q", "-m", "recipes"});
    git_in(project.path(), {"remote", "add", "origin", file_url(project.path())});
    // the index: a clone of a bare repository, pushed to
    upstream.write("seed/index.toml", "format = 1\n");
    git_in(upstream.path(), {"init", "-q", "--bare", "index.git"});
    git_in(upstream.path() / "seed", {"init", "-q"});
    git_in(upstream.path() / "seed", {"add", "."});
    git_in(upstream.path() / "seed", {"commit", "-q", "-m", "index"});
    git_in(upstream.path() / "seed", {"push", "-q", file_url(upstream.path() / "index.git"), "HEAD:refs/heads/main"});
    git_in(upstream.path(), {"clone", "-q", "-b", "main", file_url(upstream.path() / "index.git"), "index"});
    std::filesystem::path const index = upstream.path() / "index";
    git_in(index, {"config", "user.name", "otok test"});
    git_in(index, {"config", "user.email", "test@otok.invalid"});
    std::string const index_arg = path_to_utf8(index);

    // a alone fails: it needs b, which the index does not have yet
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "recipes/a"}), 1);
    EXPECT_NE(err.str().find("the index has no recipe 'p/b'"), std::string::npos) << err.str();

    // every recipe of the checkout, published together: a's dependency b is the one published with it; b is built with
    // the defaults and with its check, and its entry records it
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--all"}), 0) << err.str();
    std::string const o = out.str();
    // numbered, as their events number them (docs/PLAN.md decision 145)
    EXPECT_NE(o.find("[1] building p/a 1.0-r1 (native) for native in */cc\n"), std::string::npos) << o;
    EXPECT_NE(o.find("[2] building p/b 2.0-r1 (native) for native in */cc\n"), std::string::npos) << o;
    EXPECT_NE(o.find("[3] building p/b 2.0-r1 (native) for native in */cc with {level = 2}\n"), std::string::npos) << o;
    // each build said done; nothing of the installs of the temporary projects (docs/PLAN.md decision 60)
    EXPECT_NE(o.find("[3] built p/b 2.0-r1 (native) for native in */cc with {level = 2} ("), std::string::npos) << o;
    EXPECT_NE(o.find("[1] built p/a 1.0-r1 (native) for native in */cc ("), std::string::npos) << o;
    // the lines of each build after its tag: the options of a recipe with checks; b with the defaults, which builds 1 and 2
    // both need, said once, by the build that built it, and no build of this process taken for another process
    std::string const e = err.str();
    std::string const b_slice = "building b 2.0 for native-" + machine_arch();
    EXPECT_NE(e.find("[3 level=2] " + b_slice), std::string::npos) << e;
    EXPECT_NE(e.find("[1] building a 1.0 for native-" + machine_arch()), std::string::npos) << e;
    std::map<std::string, int> said;  // a line without its tag: how many times
    std::istringstream lines{e};
    for (std::string line; std::getline(lines, line);) {
        ASSERT_TRUE(line.starts_with("[")) << line << "\n" << e;
        std::size_t const tag_end = line.find("] ");
        ASSERT_NE(tag_end, std::string::npos) << line;
        std::string const rest = line.substr(tag_end + 2);
        ++said[rest.starts_with("built ") ? rest.substr(0, rest.rfind(" (")) : rest];  // without the time
    }
    // b twice, with the defaults and with level = 2; a once; each download once
    EXPECT_EQ(said[b_slice], 2) << e;
    EXPECT_EQ(said["built b 2.0 for native-" + machine_arch()], 2) << e;
    EXPECT_EQ(said["building a 1.0 for native-" + machine_arch()], 1) << e;
    for (auto const& [line, times] : said) {
        if (line.starts_with("downloading ")) {
            EXPECT_EQ(times, 1) << line << "\n" << e;
        }
    }
    EXPECT_EQ(e.find("another otok process"), std::string::npos) << e;
    for (char const* internal : {"inputs in the cache", "otok.lock", "slices: ", "output 'Otok'"}) {
        EXPECT_EQ(o.find(internal), std::string::npos) << internal << "\n" << o;
    }
    EXPECT_EQ(err.str().find("packaging "), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("toolchain of 'native'"), err.str().rfind("toolchain of 'native'")) << err.str();  // once
    EXPECT_TRUE(o.ends_with("added recipes/p/a/native/1.0-r1.toml\nadded recipes/p/b/native/2.0-r1.toml\npushed to the index\n")) << o;
    // an entry says nothing of the build (docs/PLAN.md decision 82)
    std::string const entry = read_file(index / "recipes" / "p" / "b" / "native" / "2.0-r1.toml").value_or("");
    EXPECT_NE(entry.find("variant = \"native\""), std::string::npos) << entry;
    EXPECT_EQ(entry.find("validated-with"), std::string::npos) << entry;
    EXPECT_EQ(read_file(index / "libraries" / "b.toml").value_or("?"), "scheme = \"dotted\"\n");
    EXPECT_EQ(git_in(index, {"status", "--porcelain"}), "");
    EXPECT_EQ(git_in(upstream.path() / "index.git", {"log", "-1", "--format=%s", "main"}), "Publish p — native: a 1.0-r1, b 2.0-r1\n");

    // nothing new; a dry run builds all the same
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--all"}), 0) << err.str();
    EXPECT_EQ(out.str(), "p/a 1.0-r1 (native) is published already\np/b 2.0-r1 (native) is published already\n");
    // a later commit of the checkout leaves the trees of the recipes as they were: still published
    project.write("README.md", "Recipes.\n");
    git_in(project.path(), {"add", "README.md"});
    git_in(project.path(), {"commit", "-q", "-m", "readme"});
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--all"}), 0) << err.str();
    EXPECT_EQ(out.str(), "p/a 1.0-r1 (native) is published already\np/b 2.0-r1 (native) is published already\n");
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a"}), 0) << err.str();
    EXPECT_NE(out.str().find("building p/a 1.0-r1 (native) for native in */cc\n"), std::string::npos) << out.str();
    EXPECT_TRUE(out.str().ends_with("built; --dry-run publishes nothing\n")) << out.str();
    // no publisher, none to find out: no build under a made-up name
    EXPECT_EQ(run({"publish", "--index", index_arg, "--dry-run", "recipes/a"}), 1);
    EXPECT_EQ(err.str(), "error: --dry-run with a checkout of the index needs --publisher NAME\n");

    // --format json: JSON lines (cli-json.md 10)
    auto const events = [&] {
        std::vector<nlohmann::json> list;
        std::istringstream lines{out.str()};
        for (std::string line; std::getline(lines, line);) {
            auto j = nlohmann::json::parse(line, nullptr, false);
            EXPECT_FALSE(j.is_discarded()) << line;
            list.push_back(std::move(j));
        }
        return list;
    };
    auto const names = [](std::vector<nlohmann::json> const& list) {
        std::string text;
        for (nlohmann::json const& e : list) {
            text += e.value("event", "?") + (e.contains("state") ? ":" + e["state"].get<std::string>() : "")
                + (e.contains("build") ? "@" + std::to_string(e["build"].get<int>()) : "") + " ";
        }
        return text;
    };
    std::string const slice = "native-" + machine_arch();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--all", "--format", "json"}), 0) << err.str();
    auto list = events();
    EXPECT_EQ(names(list), "start index recipe recipe publication:published-already end ");
    EXPECT_EQ(list[1], nlohmann::json::parse(R"({"event": "index", "index": ")" + path_to_utf8(std::filesystem::absolute(index).lexically_normal().generic_u8string()) + R"(", "checkout": true, "publisher": "p"})"));
    nlohmann::json recipe_a = list[2];
    ASSERT_TRUE(recipe_a["source"].is_object()) << recipe_a;
    EXPECT_EQ(recipe_a["source"]["path"], "recipes/a");
    recipe_a.erase("source");
    EXPECT_EQ(recipe_a, nlohmann::json::parse(R"({"event": "recipe", "recipe": "p/a", "library": "a", "variant": "native", "version": "1.0",
        "revision": 1, "entry": "recipes/p/a/native/1.0-r1.toml", "published": true, "build-on": ["*/cc"], "programs": [], "program-conditions": {}, "working-tree": null})"));
    EXPECT_EQ(list[4], nlohmann::json::parse(R"({"event": "publication", "state": "published-already", "entries": [],
        "published": ["recipes/p/a/native/1.0-r1.toml", "recipes/p/b/native/2.0-r1.toml"], "pull-request": null, "registered": null})"));

    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
    list = events();
    EXPECT_EQ(names(list), "start index recipe build:queued@1 build:building@1 slice:cached@1 slice:cached@1 build:built@1 publication:dry-run end ")
        << out.str();
    nlohmann::json build = list[4];
    EXPECT_EQ(build["environment"].get<std::string>().ends_with("/cc"), true) << build;
    build.erase("environment");
    EXPECT_EQ(build, nlohmann::json::parse(R"({"event": "build", "state": "building", "build": 1, "recipe": "p/a", "library": "a",
        "variant": "native", "version": "1.0", "revision": 1, "target": "native", "platforms": ["native"], "options": null, "seconds": null})"));
    EXPECT_TRUE(list[7]["seconds"].is_number()) << list[7];
    EXPECT_EQ(list[5]["slice"], slice);
    EXPECT_EQ(list[8]["entries"], nlohmann::json::array());
    EXPECT_EQ(err.str().find("builds:"), std::string::npos) << err.str();  // one build: no list, no tags
    // several: the list of the builds once on standard error, which nothing else lists (docs/PLAN.md decision 145)
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--all", "--format", "json"}), 0) << err.str();
    EXPECT_TRUE(err.str().starts_with("3 builds:\n  [1] p/a 1.0-r1 (native) for native in */cc\n  [2] p/b 2.0-r1 (native) for native in */cc\n"
                                      "  [3] p/b 2.0-r1 (native) for native in */cc with {level = 2}\n")) << err.str();

    // a failed build publishes nothing
    write_recipe("a", "1.1", "function build(slice, options, deps)\n    error('broken')\nend\n");
    git_in(project.path(), {"commit", "-q", "-am", "a 1.1"});
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "recipes/a"}), 1);
    EXPECT_NE(err.str().find("error: the build of p/a 1.1-r1 (native) for native in */cc failed; nothing is published"), std::string::npos) << err.str();
    EXPECT_FALSE(std::filesystem::exists(index / "recipes" / "p" / "a" / "1.1-r1.toml"));
    // as JSON: the slice failed with its log, the build's error, then the publication's
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "recipes/a", "--format", "json"}), 1);
    list = events();
    EXPECT_EQ(names(list), "start index recipe build:queued@1 build:building@1 slice:building@1 slice:failed@1 diagnostic@1 "
                           "build:failed@1 diagnostic end ") << out.str();
    nlohmann::json const& failed_slice = list[6];
    EXPECT_EQ(failed_slice["library"], "a");
    EXPECT_NE(failed_slice["message"].get<std::string>().find("broken"), std::string::npos) << failed_slice;
    EXPECT_TRUE(failed_slice["log"].is_string()) << failed_slice;
    EXPECT_EQ(failed_slice["hint"], nullptr);
    EXPECT_NE(list[9]["message"].get<std::string>().find("the build of p/a 1.1-r1 (native) for native in */cc failed; nothing is published"),
        std::string::npos) << list[9];
    EXPECT_EQ(list.back(), nlohmann::json::parse(R"({"event": "end", "exit": 1})"));
    EXPECT_EQ(err.str().find("error:"), std::string::npos) << err.str();
}

// otok publish --dry-run --working-tree (docs/PLAN.md decision 146): a recipe directory with changes not committed, built as a
// publication builds it, from the directory itself; nothing published.
TEST_F(builder_test, publish_dry_run_builds_a_working_tree)
{
    auto git = find_git(current_environment());
    if (!git) GTEST_SKIP() << "git is not in PATH";
    auto const git_in = [&](std::filesystem::path const& dir, std::vector<std::string> args) {
        std::vector<std::string> full{"-c", "user.name=otok test", "-c", "user.email=test@otok.invalid", "-c", "core.autocrlf=false"};
        full.insert(full.end(), args.begin(), args.end());
        auto done = run_git(*git, full, dir, upstream.path() / "setup.log", true);
        EXPECT_TRUE(done.has_value()) << (done ? "" : done.error().message);
        return done.value_or("");
    };
    git_in(project.path(), {"init", "-q"});
    git_in(project.path(), {"add", "."});
    git_in(project.path(), {"commit", "-q", "-m", "recipes"});
    git_in(project.path(), {"remote", "add", "origin", file_url(project.path())});
    upstream.write("seed/index.toml", "format = 1\n");
    git_in(upstream.path(), {"init", "-q", "--bare", "index.git"});
    git_in(upstream.path() / "seed", {"init", "-q"});
    git_in(upstream.path() / "seed", {"add", "."});
    git_in(upstream.path() / "seed", {"commit", "-q", "-m", "index"});
    git_in(upstream.path() / "seed", {"push", "-q", file_url(upstream.path() / "index.git"), "HEAD:refs/heads/main"});
    git_in(upstream.path(), {"clone", "-q", "-b", "main", file_url(upstream.path() / "index.git"), "index"});
    std::filesystem::path const index = upstream.path() / "index";
    std::string const index_arg = path_to_utf8(index);

    // b 2.1, not committed: refused by a publication, built by a dry run of the working tree
    write_recipe("b", "2.1", build_lua("b"), options_of_b);
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/b"}), 1);
    EXPECT_NE(err.str().find("has changes that are not committed"), std::string::npos) << err.str();
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--working-tree", "recipes/b"}), 1);
    EXPECT_EQ(err.str(), "error: --working-tree builds recipes that are not committed or pushed, which are never published: give --dry-run with it\n");
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--working-tree", "--all"}), 1);
    EXPECT_EQ(err.str(), "error: --working-tree builds the directories it is given; name them instead of --all\n");

    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--working-tree", "recipes/b"}), 0) << err.str();
    EXPECT_NE(out.str().find("building p/b 2.1-r1 (native) for native in */cc\n"), std::string::npos) << out.str();
    EXPECT_TRUE(out.str().ends_with("built; --dry-run publishes nothing\n")) << out.str();
    std::string const tree = path_to_utf8(std::filesystem::absolute(project.path() / "recipes" / "b").lexically_normal().generic_u8string());
    EXPECT_NE(err.str().find("note: p/b 2.1-r1 (native) is built from the working tree '" + tree + "': whether it is committed and pushed, and its "
                             "entry's recipe-source, are not checked\n"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("local inputs"), std::string::npos) << err.str();  // the publication's lock is never kept
    EXPECT_GT(entries(slices_of("b", "2.1")), 0u);
    EXPECT_FALSE(std::filesystem::exists(index / "recipes"));
    EXPECT_EQ(git_in(index, {"status", "--porcelain"}), "");

    // as JSON: the recipe event says where it is built from, and no git source
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--working-tree", "recipes/b", "--format", "json"}), 0) << err.str();
    std::istringstream lines{out.str()};
    nlohmann::json recipe_event, publication_event;
    for (std::string line; std::getline(lines, line);) {
        auto j = nlohmann::json::parse(line);
        if (j["event"] == "recipe") recipe_event = j;
        if (j["event"] == "publication") publication_event = j;
    }
    EXPECT_EQ(recipe_event["working-tree"], tree) << recipe_event;
    EXPECT_EQ(recipe_event["source"], nullptr) << recipe_event;
    EXPECT_EQ(recipe_event["version"], "2.1");
    EXPECT_EQ(publication_event["state"], "dry-run") << publication_event;
    EXPECT_EQ(publication_event["entries"], nlohmann::json::array({"recipes/p/b/native/2.1-r1.toml"})) << publication_event;

    // committed, the same tree: its slices are those built from the working tree (the key holds the recipe's tree hash)
    git_in(project.path(), {"commit", "-q", "-am", "b 2.1"});
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/b"}), 0) << err.str();
    EXPECT_EQ(err.str().find("building b 2.1"), std::string::npos) << err.str();

    // outside a git checkout too
    ASSERT_TRUE(copy_tree(project.path() / "recipes" / "b", upstream.path() / "loose" / "b").has_value());
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--working-tree", path_to_utf8(upstream.path() / "loose" / "b")}), 0)
        << err.str();
    EXPECT_TRUE(out.str().ends_with("built; --dry-run publishes nothing\n")) << out.str();
}

// otok publish and the shared build cache (cache.md 12.2): the dependencies from the stores, the recipes published built
// here; what it builds is pushed.
TEST_F(builder_test, publish_takes_dependencies_from_a_build_cache)
{
    auto git = find_git(current_environment());
    if (!git) GTEST_SKIP() << "git is not in PATH";
    auto const git_in = [&](std::filesystem::path const& dir, std::vector<std::string> args) {
        std::vector<std::string> full{"-c", "user.name=otok test", "-c", "user.email=test@otok.invalid", "-c", "core.autocrlf=false"};
        full.insert(full.end(), args.begin(), args.end());
        auto done = run_git(*git, full, dir, upstream.path() / "setup.log", true);
        EXPECT_TRUE(done.has_value()) << (done ? "" : done.error().message);
        return done.value_or("");
    };
    git_in(project.path(), {"init", "-q"});
    git_in(project.path(), {"add", "."});
    git_in(project.path(), {"commit", "-q", "-m", "recipes"});
    git_in(project.path(), {"remote", "add", "origin", file_url(project.path())});
    upstream.write("seed/index.toml", "format = 1\n");
    git_in(upstream.path(), {"init", "-q", "--bare", "index.git"});
    git_in(upstream.path() / "seed", {"init", "-q"});
    git_in(upstream.path() / "seed", {"add", "."});
    git_in(upstream.path() / "seed", {"commit", "-q", "-m", "index"});
    git_in(upstream.path() / "seed", {"push", "-q", file_url(upstream.path() / "index.git"), "HEAD:refs/heads/main"});
    git_in(upstream.path(), {"clone", "-q", "-b", "main", file_url(upstream.path() / "index.git"), "index"});
    std::filesystem::path const index = upstream.path() / "index";
    git_in(index, {"config", "user.name", "otok test"});
    git_in(index, {"config", "user.email", "test@otok.invalid"});
    std::string const index_arg = path_to_utf8(index);
    // b in the index, a published after it: a's builds take b from the index
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "recipes/b"}), 0) << err.str();

    test::temp_dir store;
    std::string const url = file_url(store.path());
    std::filesystem::path const config = upstream.path() / "config.toml";
    std::ofstream{config} << "[[build-cache]]\nurl = \"" << url << "\"\npush = true\n";
    env["OTOK_CONFIG"] = path_to_utf8(config);
    // the state of each slice of a's build, by library
    auto const slices = [&] {
        std::map<std::string, std::string> states;
        std::istringstream lines{out.str()};
        for (std::string line; std::getline(lines, line);) {
            auto j = nlohmann::json::parse(line, nullptr, false);
            if (j.is_discarded() || j.value("event", "") != "slice") continue;
            std::string& s = states[j.value("library", "?")];
            s += (s.empty() ? "" : " ") + j.value("state", "?");
            if (j.contains("from") && j["from"].is_string()) s += " from " + j["from"].get<std::string>();
        }
        return states;
    };

    // built here, both pushed: the slices of index recipes are no paths of this machine
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
    auto states = slices();
    EXPECT_EQ(states["b"], "building built") << out.str();
    EXPECT_EQ(states["a"], "building built") << out.str();
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator{store.path() / "ac"}, std::filesystem::directory_iterator{}), 2);

    // another machine: b from the store, a built though the store has it too, since its build is what a publication says
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
    states = slices();
    EXPECT_EQ(states["b"], "cached from " + url) << out.str();
    EXPECT_EQ(states["a"], "building built") << out.str();
    // published together, b is built here too: in its own build and in a's, where the store is not asked of it
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "--all", "--format", "json"}), 0) << err.str();
    EXPECT_EQ(out.str().find("\"from\":\"" + url + "\""), std::string::npos) << out.str();

    // --no-build-cache: the local cache alone
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--no-build-cache", "--format", "json"}), 0)
        << err.str();
    states = slices();
    EXPECT_EQ(states["b"], "building built") << out.str();
    EXPECT_EQ(states["a"], "building built") << out.str();

    // what the local cache holds of the recipe published, built and fetched by a run that pushed nothing (a dry run of its
    // working tree, otok bump's download), is pushed by the next publication to the stores that lack it: its slice and its
    // source (cache.md 12.3, 12.5); b, a dependency only, is not
    {
        test::temp_dir fresh_store;
        std::string const second_url = file_url(fresh_store.path());
        std::ofstream{config} << "[[build-cache]]\nurl = \"" << second_url << "\"\npush = true\npush-local = true\n";
        ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
        states = slices();
        EXPECT_EQ(states["a"], "cached") << out.str();
        EXPECT_EQ(states["b"], "cached") << out.str();
        EXPECT_EQ(std::distance(std::filesystem::directory_iterator{fresh_store.path() / "ac"}, std::filesystem::directory_iterator{}), 1) << err.str();
        EXPECT_TRUE(std::filesystem::exists(fresh_store.path() / "cas" / hashes["a"])) << err.str();
        EXPECT_NE(err.str().find("pushed a 1.0"), std::string::npos) << err.str();
        // in the store then: nothing sent again
        ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
        EXPECT_EQ(err.str().find("pushed "), std::string::npos) << err.str();
        std::ofstream{config} << "[[build-cache]]\nurl = \"" << url << "\"\npush = true\n";
    }

    // input archives (cache.md 12.5): the source a publication downloads is pushed (with push-local: its URL is a file here)
    std::ofstream{config} << "[[build-cache]]\nurl = \"" << url << "\"\npush = true\npush-local = true\n";
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
    EXPECT_TRUE(std::filesystem::exists(store.path() / "cas" / hashes["a"])) << err.str();
    // ... and never taken from the store for the recipe published, unless --sources-from-build-cache
    std::filesystem::path const source = upstream.path() / "a-1.0.tar.gz";
    std::filesystem::rename(source, upstream.path() / "a-1.0.tar.gz.away");
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    EXPECT_NE(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0);
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--sources-from-build-cache", "--format", "json"}), 0)
        << err.str();
    // ... or with `publish-sources` of the store
    std::ofstream{config} << "[[build-cache]]\nurl = \"" << url << "\"\npublish-sources = true\n";
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    EXPECT_EQ(run({"publish", "--index", index_arg, "--publisher", "p", "--dry-run", "recipes/a", "--format", "json"}), 0) << err.str();
    std::filesystem::rename(upstream.path() / "a-1.0.tar.gz.away", source);
}

// ---- the work directories of dev slices (otok-dev-toml.md 4)

namespace {

std::filesystem::file_time_type time_of(std::filesystem::path const& file)
{
    return std::filesystem::last_write_time(file);
}

void set_time(std::filesystem::path const& file, std::chrono::seconds ago)
{
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - ago);
}

}

TEST(dev_tree, synchronizes_only_what_changed)
{
    test::temp_dir dir;
    dir.write("tree/a.c", "int a;\n");
    dir.write("tree/sub/b.c", "int b;\n");
    dir.write("tree/.git/HEAD", "ref: refs/heads/main\n");
    dir.write("res/r.txt", "r\n");
    dir.write("res/unlisted.txt", "not taken\n");  // the tree names its files, as git lists a checkout's
    set_time(dir.path() / "tree/a.c", std::chrono::seconds{100});
    std::filesystem::path const source = dir.path() / "work/source";
    std::vector<synced_tree> const trees{{dir.path() / "tree", "", std::nullopt}, {dir.path() / "res", "modules/res", std::vector<std::string>{"r.txt", "gone.txt"}}};

    dev_record first;
    std::map<std::string, std::filesystem::path> origins;
    auto copied = sync_trees(trees, source, {}, first, {}, origins);
    ASSERT_TRUE(copied) << copied.error().message;
    EXPECT_EQ(*copied, (std::set<std::string>{"a.c", "modules/res/r.txt", "sub/b.c"}));
    EXPECT_EQ(read_file(source / "modules/res/r.txt").value_or("?"), "r\n");
    EXPECT_FALSE(std::filesystem::exists(source / ".git"));
    EXPECT_FALSE(std::filesystem::exists(source / "modules/res/unlisted.txt"));
    // the time of the working tree, which the build tool compares
    EXPECT_EQ(time_of(source / "a.c"), time_of(dir.path() / "tree/a.c"));
    EXPECT_EQ(origins.at("modules/res/r.txt"), dir.path() / "res/r.txt");

    // what the build wrote stays; a changed file is copied, a removed one goes, the rest is left
    dir.write("work/source/generated.h", "#define G 1\n");
    dir.write("tree/sub/b.c", "int b = 2;\n");
    std::filesystem::remove(dir.path() / "tree/a.c");
    dir.write("tree/c.c", "int c;\n");
    auto const r_time = time_of(source / "modules/res/r.txt");
    dev_record second;
    copied = sync_trees(trees, source, first, second, {}, origins);
    ASSERT_TRUE(copied) << copied.error().message;
    EXPECT_EQ(*copied, (std::set<std::string>{"c.c", "sub/b.c"}));
    EXPECT_EQ(read_file(source / "sub/b.c").value_or("?"), "int b = 2;\n");
    EXPECT_FALSE(std::filesystem::exists(source / "a.c"));
    EXPECT_TRUE(std::filesystem::exists(source / "generated.h"));
    EXPECT_EQ(time_of(source / "modules/res/r.txt"), r_time);
    EXPECT_EQ(second.files.size(), 3u);

    // forced, or with its copy gone
    std::filesystem::remove(source / "c.c");
    dev_record third;
    copied = sync_trees(trees, source, second, third, {"modules/res/r.txt"}, origins);
    ASSERT_TRUE(copied) << copied.error().message;
    EXPECT_EQ(*copied, (std::set<std::string>{"c.c", "modules/res/r.txt"}));
}

TEST(dev_tree, keeps_its_record)
{
    test::temp_dir dir;
    dev_record r;
    r.key = "a = 1\nb = \"x\"\n";
    r.directory = "O:/dev/0123/zlib-macos";
    r.patches = "abc";
    r.files["src/a b.c"] = {12, 1761731045123456789};
    r.files["\"quoted\".h"] = {0, -5};
    ASSERT_TRUE(write_dev_record(dir.path() / "dev.toml", r));
    auto read = read_dev_record(dir.path() / "dev.toml");
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read->key, r.key);
    EXPECT_EQ(read->directory, r.directory);
    EXPECT_EQ(read->patches, r.patches);
    EXPECT_EQ(read->files, r.files);
    EXPECT_FALSE(read_dev_record(dir.path() / "missing.toml").has_value());
    dir.write("bad.toml", "[files]\n\"a\" = 1\n");
    EXPECT_FALSE(read_dev_record(dir.path() / "bad.toml").has_value());
}

TEST(dev_tree, finds_the_files_of_patches)
{
    std::string const patch = "diff --git a/src/a.c b/src/a.c\r\n--- a/src/a.c\r\n+++ b/src/a.c\r\n@@ -1 +1 @@\r\n-a\r\n+b\r\n"
                              "diff --git a/new.h b/new.h\nnew file mode 100644\n--- /dev/null\n+++ b/new.h\t2026-10-29\n@@ -0,0 +1 @@\n+n\n";
    EXPECT_EQ(patched_files(patch), (std::set<std::string>{"new.h", "src/a.c"}));
}

namespace {

std::size_t files_in(std::filesystem::path const& dir)
{
    std::error_code ec;
    std::size_t n = 0;
    for (auto const& e : std::filesystem::directory_iterator{dir, ec}) n += e.is_regular_file() ? 1 : 0;
    return n;
}

}

// A toolchain that is not reproducible (cl of MSVC, cache.md 12.3): what a store has of its slices stays, no archive is made
// and nothing compared, by a build or by otok cache push; a reproducible one is told of the difference
TEST_F(builder_test, keeps_what_a_store_has_of_a_toolchain_not_reproducible)
{
    test::temp_dir store;
    std::string const url = file_url(store.path());
    env["OTOK_CONFIG"] = path_to_utf8(project.path() / "config.toml");
    project.write("config.toml", "[[build-cache]]\nurl = \"" + url + "\"\npush = true\npush-local = true\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    ASSERT_EQ(files_in(store.path() / "ac"), 2u);
    // the descriptors name other archives, which the store does not have: built on another machine
    for (auto const& d : std::filesystem::directory_iterator{store.path() / "ac"}) {
        std::string text = read_file(d.path()).value_or("?");
        text.replace(text.find("archive = \"") + 11, 64, std::string(64, 'a'));
        ASSERT_TRUE(write_file_atomic(d.path(), text));
    }

    toolchain.reproducible = false;
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();
    EXPECT_EQ(err.str().find("already with other contents"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("pushed: 0, in the stores already: 2, not pushed: 0"), std::string::npos) << out.str();
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("built b 2.0"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("already with other contents"), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("pushed b 2.0"), std::string::npos) << err.str();

    // a reproducible one: a build keeps what the store has too (asked first, no archive made); otok cache push compares
    toolchain.reproducible = true;
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("already with other contents"), std::string::npos) << err.str();
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();
    EXPECT_NE(err.str().find("b 2.0 native-" + machine_arch() + " is in '" + url + "' already with other contents"), std::string::npos)
        << err.str();
}

// A build cache shared by machines (cache.md 12, docs/PLAN.md decision 142): slices pushed after their build, taken from
// the store instead of a build on another machine (here: after the local cache is cleaned), their sources not fetched
TEST_F(builder_test, shares_slices_through_a_build_cache)
{
    test::temp_dir store;
    std::string const url = file_url(store.path());
    std::string const slice = "native-" + machine_arch();
    env["OTOK_CONFIG"] = path_to_utf8(project.path() / "config.toml");

    // the recipes of the fixture are paths of this machine: not pushed without push-local
    project.write("config.toml", "[[build-cache]]\nurl = \"" + url + "\"\npush = true\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("pushed"), std::string::npos) << err.str();
    EXPECT_FALSE(std::filesystem::exists(store.path() / "ac"));

    project.write("config.toml", "[[build-cache]]\nurl = \"" + url + "\"\npush = true\npush-local = true\n");
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("pushed b 2.0 for " + slice + " to '" + url + "'\n"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("pushed a 1.0 for " + slice + " to '" + url + "'\n"), std::string::npos) << err.str();
    ASSERT_EQ(files_in(store.path() / "ac"), 2u);
    // the archives of both slices and both sources (cache.md 12.5)
    EXPECT_EQ(files_in(store.path() / "cas"), 4u);
    EXPECT_TRUE(std::filesystem::exists(store.path() / "cas" / hashes["b"]));
    EXPECT_NE(err.str().find("pushed " + urls["b"] + " to '" + url + "'\n"), std::string::npos) << err.str();
    for (auto const& d : std::filesystem::directory_iterator{store.path() / "ac"}) {
        std::string const text = read_file(d.path()).value_or("?");
        EXPECT_EQ(d.path().filename().string().size(), 64u);
        EXPECT_NE(text.find("format = 1\n"), std::string::npos) << text;
        EXPECT_NE(text.find("otok = \"" + std::string{build_info::version} + "\"\n"), std::string::npos) << text;
    }
    // the slice entries carry their license files (cache.md 7.1)
    for (auto const& d : std::filesystem::directory_iterator{slices_of("b", "2.0")}) {
        if (d.is_directory()) {
            EXPECT_EQ(read_file(d.path() / "licenses" / "LICENSE").value_or("?"), "The license of b.\r\n");
        }
    }

    // another machine: what the store has, with nothing of the sources fetched
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"cache", "status"}), 0) << err.str();
    EXPECT_NE(out.str().find("b 2.0 " + slice + ": in '" + url + "'\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("slices: 2 (0 in the local cache, 2 in stores, 0 to be built)\n"), std::string::npos) << out.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("b 2.0 " + slice + ": from " + url), std::string::npos) << err.str();
    EXPECT_EQ(err.str().find("building"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("no inputs to fetch\n"), std::string::npos) << out.str();
    EXPECT_FALSE(std::filesystem::exists(cache.path() / "downloads" / "sha256" / hashes["b"]));
    EXPECT_EQ(read_file(project.path() / "Otok" / "b" / "licenses" / "LICENSE").value_or("?"), "The license of b.\r\n");
    ASSERT_EQ(run({"cache", "status"}), 0) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 in the local cache, 0 in stores, 0 to be built)\n"), std::string::npos) << out.str();
    // as JSON lines: from the store
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install", "--format", "json"}), 0) << err.str();
    EXPECT_NE(out.str().find("\"from\":\"" + url + "\""), std::string::npos) << out.str();

    // otok cache push: what the local cache holds, once
    std::filesystem::remove_all(store.path() / "ac");
    std::filesystem::remove_all(store.path() / "cas");
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();
    EXPECT_NE(out.str().find("pushed: 2, in the stores already: 0, not pushed: 0"), std::string::npos) << out.str();
    // the sources were not fetched: the slices came from the store
    EXPECT_NE(out.str().find("inputs pushed: 0\n"), std::string::npos) << out.str();
    ASSERT_EQ(run({"cache", "push", "b"}), 0) << err.str();
    EXPECT_NE(out.str().find("pushed: 0, in the stores already: 1, not pushed: 0"), std::string::npos) << out.str();
    EXPECT_EQ(run({"cache", "push", "zlib"}), 1);
    EXPECT_NE(err.str().find("'zlib' is not a dependency of this project"), std::string::npos) << err.str();
    // a descriptor naming other contents: a build that is not reproducible, the first push staying
    for (auto const& d : std::filesystem::directory_iterator{store.path() / "ac"}) {
        std::string text = read_file(d.path()).value_or("?");
        std::size_t const at = text.find("archive = \"") + 11;
        text.replace(at, 64, std::string(64, 'a'));
        ASSERT_TRUE(write_file_atomic(d.path(), text));
    }
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();
    EXPECT_NE(err.str().find("is in '" + url + "' already with other contents"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("its build is not reproducible; the first push stays"), std::string::npos) << err.str();
    std::filesystem::remove_all(store.path() / "ac");
    std::filesystem::remove_all(store.path() / "cas");
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();

    // a damaged archive: a warning, and the slice built here
    for (auto const& d : std::filesystem::directory_iterator{store.path() / "cas"}) ASSERT_TRUE(write_file_atomic(d.path(), "junk"));
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("does not have the SHA-256 and size its descriptor names; not taken"), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("built b 2.0 for " + slice), std::string::npos) << err.str();
    // ... its source downloaded and pushed; damaged in the store, a warning and the source's own location (cache.md 12.5)
    EXPECT_EQ(sha256_file(store.path() / "cas" / hashes["b"]).value_or("?"), hashes["b"]);
    ASSERT_TRUE(write_file_atomic(store.path() / "cas" / hashes["b"], "junk"));
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("warning: the build cache '" + url + "': cas/" + hashes["b"] + " does not have that SHA-256\n"), std::string::npos)
        << err.str();
    EXPECT_NE(err.str().find("downloading " + urls["b"]), std::string::npos) << err.str();

    // --no-build-cache: the local cache alone
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install", "--no-build-cache"}), 0) << err.str();
    EXPECT_EQ(err.str().find(url), std::string::npos) << err.str();
    EXPECT_NE(err.str().find("built b 2.0 for " + slice), std::string::npos) << err.str();

    // a store that is no directory: a warning, the build goes on without it
    project.write("config.toml", "[[build-cache]]\nurl = \"" + file_url(store.path() / "missing") + "\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("is not a directory; it is not used"), std::string::npos) << err.str();
}

// The tools of slices found in a cache are neither fetched nor built (cache.md 12.2); a slice built after all, its store's
// archive damaged, has them built when it comes to them
TEST_F(builder_test, tools_of_slices_found_in_a_cache_are_not_built)
{
    write_recipe("gen", "1.0", "function build(slice)\n    otok.write(slice.prefix .. '/bin/gen', 'generator')\n"
        "    otok.write(slice.prefix .. '/lib/libgen.a', '!<arch>\\n')\n"
        "    return { libraries = { gen = slice.prefix .. '/lib/libgen.a' }, headers = slice.prefix }\nend\n");
    write_recipe("b", "2.0", build_lua("b", "    assert(otok.read(deps.tools.gen.bin .. '/gen') == 'generator')\n"),
        options_of_b + "[tool-deps.gen]\nversion = \">= 1\"\ndefault-recipe = \"p/gen\"\n");
    project.write("otok.toml", manifest + "[tool-deps.gen]\nrecipe = { path = \"recipes/gen\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("building tool gen 1.0"), std::string::npos) << err.str();

    // the tool's entry gone (garbage collection): b and a are in the cache, gen is not needed
    std::filesystem::remove_all(slices_of("gen", "1.0"));
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_EQ(err.str().find("tool gen"), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();

    // in a store whose archives are damaged: b is built after all, and gen for it
    test::temp_dir store;
    std::string const url = file_url(store.path());
    project.write("config.toml", "[[build-cache]]\nurl = \"" + url + "\"\npush = true\npush-local = true\n");
    env["OTOK_CONFIG"] = path_to_utf8(project.path() / "config.toml");
    ASSERT_EQ(run({"cache", "push"}), 0) << err.str();
    EXPECT_NE(out.str().find("pushed: 2,"), std::string::npos) << out.str();
    for (auto const& d : std::filesystem::directory_iterator{store.path() / "cas"}) ASSERT_TRUE(write_file_atomic(d.path(), "junk"));
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    EXPECT_NE(e.find("not taken"), std::string::npos) << e;
    EXPECT_LT(e.find("building tool gen 1.0"), e.find("building b 2.0")) << e;
    EXPECT_NE(out.str().find("slices: 3 (0 from the cache)\n"), std::string::npos) << out.str();
}

// An HTTP store (cache.md 12.4), its token from 'token-file': pushed to, taken from; a store that fails three times in a row is
// asked no more and the slices are built
TEST_F(builder_test, shares_slices_through_an_http_store)
{
    std::string const slice = "native-" + machine_arch();
    std::string const url = "https://cache.example.com/otok";
    test::fake_http_store server{url, "s3cret"};
    http = server.transport();
    project.write("token", "s3cret\n");
    project.write("config.toml", "[[build-cache]]\nurl = \"" + url + "\"\npush = true\npush-local = true\ntoken-file = \""
        + path_to_utf8((project.path() / "token").generic_u8string()) + "\"\n");
    env["OTOK_CONFIG"] = path_to_utf8(project.path() / "config.toml");

    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("pushed b 2.0 for " + slice + " to '" + url + "'\n"), std::string::npos) << err.str();
    std::size_t descriptors = 0;
    for (auto const& [path, content] : server.files()) descriptors += path.starts_with("ac/") ? 1 : 0;
    EXPECT_EQ(descriptors, 2u);

    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("b 2.0 " + slice + ": from " + url), std::string::npos) << err.str();
    EXPECT_NE(out.str().find("slices: 2 (2 from the cache)\n"), std::string::npos) << out.str();
    EXPECT_EQ(err.str().find("s3cret"), std::string::npos) << err.str();

    // unreachable: a warning for each failure, the store given up after three in a row, the slices built here
    server.set_failing(true);
    ASSERT_EQ(run({"clean"}), 0) << err.str();
    ASSERT_EQ(run({"install"}), 0) << err.str();
    std::string const e = err.str();
    for (std::string const warning : {"connection refused; 3 failures in a row: it is not asked again in this command",
             "connection refused; 3 failed pushes in a row: it is not pushed to again in this command"}) {
        ASSERT_NE(e.find(warning), std::string::npos) << e;
        EXPECT_EQ(e.find(warning, e.find(warning) + 1), std::string::npos) << e;
    }
    EXPECT_NE(e.find("built b 2.0 for " + slice), std::string::npos) << e;
}

// A resource without dest from otok.dev.toml (otok-dev-toml.md 4): a copy in the work directory, which the sandbox reads, not
// the user's working tree; made anew at each build
TEST_F(builder_test, dev_resources_without_dest_are_copied_into_the_work_directory)
{
    upstream.write("r/r.txt", "locked\n");
    test::write_tar_gz(upstream.path() / "r.tar.gz", {{"r/r.txt", "locked\n"}});
    std::string const sha = sha256_file(upstream.path() / "r.tar.gz").value_or("?");
    write_recipe("b", "2.0",
        build_lua("b", "    local r = slice.resources.r\n"
                       "    local work = slice.build:sub(1, -7)\n"
                       "    otok.log('resource ' .. (r:sub(1, #work) == work and 'in the work directory' or 'elsewhere') .. ' at '\n"
                       "        .. r:sub(#work + 1) .. ': ' .. otok.read(r .. '/r.txt'))\n"),
        options_of_b + "[[resource]]\nname = \"r\"\nurl = \"" + file_url(upstream.path() / "r.tar.gz") + "\"\nsha256 = \"" + sha + "\"\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();

    project.write("work/r/r.txt", "mine\n");
    project.write("otok.dev.toml", "[deps.b]\nresources = { r = \"work/r\" }\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("resource in the work directory at /resources/r: mine"), std::string::npos) << err.str();
    project.write("work/r/r.txt", "changed\n");
    ASSERT_EQ(run({"install"}), 0) << err.str();
    EXPECT_NE(err.str().find("resource in the work directory at /resources/r: changed"), std::string::npos) << err.str();
}

// ---- the static archives hidden in a dynamic slice (otok-toml.md 5.2, docs/PLAN.md decision 178)

namespace {

struct hidden_graph
{
    struct edge
    {
        std::string library;
        bool export_symbols = false;
        std::optional<std::vector<std::string>> platform;  // `when = { platform = … }` of the edge
    };

    otok::test::temp_dir dir;
    resolution r;
    std::map<std::string, built_slice> slices;

    // `p` dynamic; every other library static with the archive `lib<library>.a`
    void add(std::string const& library, std::vector<edge> const& edges)
    {
        auto rec = std::make_shared<otok::recipe>();
        rec->library = library;
        for (edge const& e : edges) {
            recipe_dependency d;
            d.library = e.library;
            d.export_symbols = e.export_symbols;
            if (e.platform) {
                condition c;
                c.platform = *e.platform;
                d.when = std::move(c);
            }
            rec->dependencies.push_back(std::move(d));
        }
        resolved_package pkg;
        pkg.library = library;
        pkg.target = "android";
        pkg.id = library;
        pkg.chosen.recipe = std::move(rec);
        pkg.configurations.resize(1);
        r.packages.push_back(std::move(pkg));
        built_slice s;
        s.spec.platform = "android";
        s.spec.linkage = library == "p" ? "dynamic" : "static";
        if (library != "p") {
            dir.write("lib" + library + ".a", "!<arch>\n");
            s.output.libraries[library] = dir.path() / ("lib" + library + ".a");
        }
        slices[library] = std::move(s);
    }

    std::vector<std::string> hidden() const
    {
        resolved_package const* p = r.find("p", "android");
        auto const archives = detail::hidden_archives(r, *p, 0, "android", "android", [&](resolved_package const& dp) -> built_slice const* {
            auto const it = slices.find(dp.library);
            return it == slices.end() ? nullptr : &it->second;
        });
        std::vector<std::string> out;
        for (auto const& a : archives) out.push_back(path_to_utf8(a.filename().generic_u8string()));
        std::ranges::sort(out);
        return out;
    }
};

using names = std::vector<std::string>;

}  // namespace

TEST(hidden_archives, an_exported_library_reached_through_another_static_one_stays_exported)
{
    for (bool const exported_first : {true, false}) {
        hidden_graph g;
        std::vector<hidden_graph::edge> edges{{"a", true}, {"b"}};
        if (!exported_first) std::ranges::reverse(edges);
        g.add("p", edges);
        g.add("a", {});
        g.add("b", {{"a"}});
        EXPECT_EQ(g.hidden(), (names{"libb.a"})) << exported_first;
    }
}

TEST(hidden_archives, an_exported_library_two_levels_deep_stays_exported)
{
    hidden_graph g;
    g.add("p", {{"b"}, {"a", true}});
    g.add("b", {{"c"}});
    g.add("c", {{"a"}});
    g.add("a", {});
    EXPECT_EQ(g.hidden(), (names{"libb.a", "libc.a"}));
}

TEST(hidden_archives, an_export_whose_when_does_not_hold_hides_the_library)
{
    hidden_graph g;
    g.add("p", {{"a", true, std::vector<std::string>{"ios"}}, {"b"}});
    g.add("a", {});
    g.add("b", {{"a"}});
    EXPECT_EQ(g.hidden(), (names{"liba.a", "libb.a"}));
}

TEST(hidden_archives, the_export_of_a_static_recipe_counts_for_nothing)
{
    hidden_graph g;
    g.add("p", {{"b"}});
    g.add("b", {{"a", true}});
    g.add("a", {});
    EXPECT_EQ(g.hidden(), (names{"liba.a", "libb.a"}));
}

TEST(hidden_archives, the_static_dependencies_of_an_exported_library_are_hidden)
{
    hidden_graph g;
    g.add("p", {{"a", true}});
    g.add("a", {{"c"}});
    g.add("c", {});
    EXPECT_EQ(g.hidden(), (names{"libc.a"}));

    hidden_graph both;
    both.add("p", {{"a", true}, {"c", true}});
    both.add("a", {{"c"}});
    both.add("c", {});
    EXPECT_TRUE(both.hidden().empty());
}

TEST(exported_libraries, those_of_the_recipe_whose_when_holds)
{
    hidden_graph g;
    g.add("p", {{"b", true}, {"a", true}, {"c", true, std::vector<std::string>{"ios"}}, {"d"}});
    EXPECT_EQ(detail::exported_libraries(*g.r.find("p", "android"), 0, "android", "android"), (std::set<std::string>{"a", "b"}));
    hidden_graph none;
    none.add("p", {{"a"}});
    EXPECT_TRUE(detail::exported_libraries(*none.r.find("p", "android"), 0, "android", "android").empty());
}
