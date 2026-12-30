// Domain: runtime-execution
#include "tools/plan_runner.hpp"
#include "tools/speculative_runner.hpp"

#include "worker/plan_executor.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <thread>

namespace revisor::tools {
namespace {

using lapilli::Json;

int usage(const std::string& message) {
    std::cerr << "revisor-native plan-run: " << message << "\n"
              << "usage: revisor-native plan-run --plan <file> --worktree <dir> --outcomes <dir> [--generation <n>]"
                 " [--max-parallel <n>] [--cpu <n>] [--ram-mb <n>]\n"
                 "       or use --speculate <pool> --ticket <file> [--seal <file>] instead of generation and capacity\n";
    return 1;
}

/** A whole non-negative number, or nullopt. */
std::optional<double> number_of(const std::string& text) {
    if (text.empty()) return std::nullopt;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0' || !(value >= 0)) return std::nullopt;
    return value;
}

} // namespace

int run_plan_command(const std::vector<std::string>& args) {
    std::string plan_path, pool, ticket, seal;
    bool overrides = false;
    worker::PlanRunOptions options;
    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    options.capacity.max_parallel = static_cast<int>(hardware);
    options.capacity.cpu = static_cast<double>(hardware);
    options.capacity.ram_mb = 0;
    for (std::size_t index = 0; index < args.size(); index += 1) {
        const std::string& flag = args[index];
        if (index + 1 >= args.size()) return usage(flag + " needs a value");
        const std::string& value = args[++index];
        if (flag == "--speculate") pool = value;
        else if (flag == "--ticket") ticket = value;
        else if (flag == "--seal") seal = value;
        else if (flag == "--plan") plan_path = value;
        else if (flag == "--worktree") options.worktree = value;
        else if (flag == "--outcomes") options.outcomes = value;
        else if (flag == "--generation" || flag == "--max-parallel" || flag == "--cpu" || flag == "--ram-mb") {
            overrides = true;
            const std::optional<double> number = number_of(value);
            if (!number) return usage(flag + " must be a non-negative number");
            if (flag == "--generation") options.generation = static_cast<long long>(*number);
            else if (flag == "--max-parallel") options.capacity.max_parallel = static_cast<int>(*number);
            else if (flag == "--cpu") options.capacity.cpu = *number;
            else options.capacity.ram_mb = *number;
        } else {
            return usage("unknown option " + flag);
        }
    }
    if (plan_path.empty()) return usage("--plan is required");
    if (options.worktree.empty()) return usage("--worktree is required");
    if (options.outcomes.empty()) return usage("--outcomes is required");
    if (options.capacity.max_parallel < 1) return usage("--max-parallel must be at least 1");

    if (!pool.empty() || !ticket.empty() || !seal.empty()) {
        if (pool.empty() || ticket.empty() || overrides)
            return usage("use --speculate <pool> --ticket <file> [--seal <file>] without capacity/generation overrides");
        try {
            return speculative_command(plan_path, options, pool, ticket, seal);
        } catch (const std::exception& error) {
            std::cerr << "revisor-native plan-run: " << error.what() << "\n";
            return 1;
        }
    }

    Json plan;
    try {
        plan = lapilli::json::parse(lapilli::fs::read_file_or_throw(plan_path, 64u << 20));
    } catch (const std::exception& error) {
        std::cerr << "revisor-native plan-run: cannot read the plan: " << error.what() << "\n";
        return 1;
    }
    try {
        std::cout << lapilli::json::stringify(worker::run_execution_plan(plan, options), 2) << "\n";
        return 0;
    } catch (const worker::PlanError& error) {
        Json out = Json::object();
        out["error"] = Json::object();
        out["error"]["code"] = error.code();
        out["error"]["message"] = error.what();
        std::cout << lapilli::json::stringify(out) << "\n";
        std::cerr << "revisor-native plan-run: " << error.code() << ": " << error.what() << "\n";
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "revisor-native plan-run: " << error.what() << "\n";
        return 2;
    }
}

} // namespace revisor::tools
