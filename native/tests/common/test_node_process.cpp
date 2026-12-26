// Domain: node-semantics
#include "common/node_process.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace node_process = revisor::node_process;

LAPILLI_TEST("the platform name and the Windows question agree") {
    const std::string name = node_process::platform();
    LAPILLI_CHECK(name == "win32" || name == "darwin" || name == "linux");
    LAPILLI_CHECK_EQ(node_process::is_windows(), name == "win32");
}

LAPILLI_TEST("this process is not gone and an impossible pid is") {
    LAPILLI_CHECK(node_process::pid() > 0);
    LAPILLI_CHECK(!node_process::is_gone(node_process::pid()));
    // Above every pid the systems hand out; not a multiple of four, which Windows pids are.
    LAPILLI_CHECK(node_process::is_gone(0x7ffffffd));
}

LAPILLI_TEST("the executable path names this test") {
    const std::filesystem::path path = lapilli::fs::from_utf8(node_process::exec_path());
    LAPILLI_CHECK(path.is_absolute());
    LAPILLI_CHECK(std::filesystem::exists(path));
    LAPILLI_CHECK(lapilli::fs::to_utf8(path.filename()).find("node_process") != std::string::npos);
}

LAPILLI_TEST("a set variable reaches the environment a child gets") {
    const std::string name = "REVISOR_NODE_PROCESS_TEST";
    const auto read = [&] { return lapilli::process::env_get(lapilli::process::current_environment(), name); };
    node_process::set_variable(name, "値 1");
    LAPILLI_CHECK(read() == std::optional<std::string>("値 1"));
    node_process::set_variable(name, std::nullopt);
    LAPILLI_CHECK(!read().has_value());
}
