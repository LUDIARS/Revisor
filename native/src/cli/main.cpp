// Domain: service-bootstrap
// revisor: the native Revisor CLI (src/cli.mjs). Stage 2 of spec/plan/native-migration.md moves the
// client commands here; the commands not ported yet answer that they are not available, so that
// nothing silently falls through to another command.
#include "cli/cloud_build.hpp"
#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/local_pr_commands.hpp"
#include "cli/push_guard.hpp"
#include "cli/service_link_config.hpp"
#include "cli/service_versions.hpp"
#include "cli/push_command.hpp"
#include "cli/simple_commands.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "lapilli/fs.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include "common/win32_text.hpp"
#include <fcntl.h>
#include <io.h>
#endif

namespace revisor::cli {
namespace {

void print_help(std::ostream& out) {
    static const char* const kLines[] = {
        "Usage:",
        "  revisor pr submit --repository <owner/name> --head-ref <branch> --title <text> [--body-file <path>] [--fast-lane]",
        "  revisor pr submit --json-file <path>   # same body the HTTP API accepts",
        "  revisor pr list [--repository <owner/name>] [--json]",
        "  revisor pr show|merge <number> [--json]",
        "  revisor pr close <number> --reason <text> [--json]   # 取り下げは理由が必須",
        "  revisor pr retry <number> [--fast-lane] [--force] [--json]",
        "                                        # --force: 止まったまま running の審査を打ち切って投げ直す",
        "  revisor pr fast-lane <number> [--session-id <id>] [--json]",
        "  revisor pr merge <number> --bypass --reason <text>   # CLI only: merge without a review",
        "  revisor pr merge <number> --defer-push               # merge locally and hold the GitHub publish",
        "  revisor publish-pending [--repository <owner/name>] [--json]  # send the held publishes",
        "  revisor pr bypassed [--all] [--json]                 # bypass merges awaiting follow-up review",
        "  revisor release <owner/name> --kind major|minor --title <text> --notes-file <path> --expected-version <version> [--github-release|--no-github-release] [--json]",
        "  revisor pr unsynced [--repository <owner/name>] [--json]  # merged PRs absent from a checkout",
        "  revisor pr bypass-reviewed <number> [--note <text>]",
        "  revisor repo register --json-file <path>",
        "  revisor repo notify <owner/name> --release <json-array> [--merged <json-array>] [--json]",
        "  revisor repo list [--json]",
        "  revisor cloud-build request --exchange <dir> --repo <path> --pr <id> --number <n> --repository <owner/name> --head <sha> --run <id> --shard <i>/<n> --test <name>... --os <os> --arch <arch> --toolchain <name>@<version> [--cmake <v>] --input <path>... [--ttl-hours <n>]",
        "  revisor cloud-build ingest --exchange <dir> --result <dir>  # 外部の結果を依頼と照合して分類 (拒否は exit 2)",
        "  revisor cloud-build status --exchange <dir> --run <id> --head <sha>",
        "  revisor repo divergence [--repository <owner/name>] [--all] [--json]  # compare base with origin",
        "  revisor repo set-workflow <owner/name> <revisor|github>  # publish via GitHub App, or plain push",
        "  revisor queue status [--json]",
        "  revisor sweep [--json]        # auto-merge the Test OK PRs that became mergeable",
        "  revisor run-worker            # started by the Revisor server only",
        "",
        "  revisor serve                 # the only process that opens the state DB; CLI and hooks call its API",
        "  dw ui  # compatibility alias for revisor serve",
        "  revisor config path",
        "  revisor config github-app status",
        "  revisor config github-app set --app-id <id> --private-key-stdin",
        "  revisor config github-app remove",
        "  revisor config discord-webhook status",
        "  revisor config discord-webhook set --stdin",
        "  revisor config discord-webhook remove",
        "  revisor config concordia-notice-token status",
        "  revisor config concordia-notice-token set --stdin   # Concordia 側と同じ鍵。審査とマージの結果の知らせに使う",
        "  revisor config concordia-notice-token remove",
        "  revisor config service-link status",
        "  revisor config service-link set --stdin   # サービス間の接続の鍵と資格 (JSON)。次の起動から開く",
        "  revisor config service-link remove",
        "  revisor secret set webhook.<name> <url>",
        "  revisor version services <service...> [--json]  # 走っている版 / ディスクの版 / リリース版",
        "  revisor version show --repo <path>",
        "  revisor version set <MAJOR.MINOR.PATCH> --repo <path>",
        "  revisor push [--repo <path>] [--branch <name>] [--remote-branch <name>]",
        "  revisor push --handoff <json-file> --session-id <Cc session> [--reconcile] [--json]",
        "               [--force-with-lease] [--actor <label>]  # 作業ブランチだけを GitHub へ送る",
        "  revisor guard-push --repo <path> [--state <path>]  # managed hook only",
        "",
    };
    std::string text;
    for (std::size_t i = 0; i < std::size(kLines); ++i) text += (i ? "\n" : "") + std::string(kLines[i]);
    out << text;
}

[[noreturn]] void not_ported(const Args& args, std::size_t words) {
    std::string name;
    for (std::size_t i = 0; i < words && i < args.size(); ++i) name += (i ? " " : "") + args[i];
    throw CliError("'revisor " + name + "' is not ported to the native CLI yet (spec/plan/native-migration.md stage 2).");
}

std::string join_args(const Args& args) {
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) out += (i ? " " : "") + args[i];
    return out;
}

/** dbRoleForCommand of src/db-access-boundary.mjs: a hand-started run-worker is refused before anything runs. */
void check_db_role(const Args& args, const Env& env) {
    if (args.size() == 1 && args[0] == "run-worker" && env.get("REVISOR_DB_ROLE") != std::optional<std::string>("worker")) {
        throw CliError("revisor run-worker は Revisor サーバが起動します。手で起動しないでください。"
                       "審査を進めるには、サーバが動いている状態で revisor pr submit / revisor pr retry を使います。");
    }
}

/** adoptDbCredentials of src/db-credentials.mjs: DB / KVS URLs never reach a child (git) of the CLI. */
void drop_db_credentials() {
    static const char* const kNames[] = {"REVISOR_DATABASE_URL", "REVISOR_KVS_URL", "TEST_DATABASE_URL", "TEST_KVS_URL"};
    for (const auto& [key, value] : lapilli::process::current_environment()) {
        std::string upper = key;
        for (char& c : upper) c = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
        for (const char* name : kNames) {
            if (upper != name) continue;
            node_process::set_variable(key, std::nullopt);
        }
    }
}

int run(const Args& args, const Io& io) {
    if (args.empty() || args[0] == "help" || args[0] == "--help") {
        print_help(io.out);
        return 0;
    }
    const Env env = Env::current();
    const auto at = [&](std::size_t i) -> std::string_view { return i < args.size() ? std::string_view(args[i]) : std::string_view("\x01"); };

    if (auto handled = run_release_command(args, env, io)) return *handled;
    if (auto handled = run_service_version_command(args, env, io)) return *handled;
    if (auto handled = run_repository_notify_command(args, env, io)) return *handled;
    if (auto handled = run_cloud_build_command(args, env, io)) return *handled;
    if (auto handled = run_local_pr_command(args, env, io)) return *handled;
    if (args[0] == "run-worker" && args.size() == 1) not_ported(args, 1);

    if (at(0) == "config" && at(1) == "path" && args.size() == 2) {
        io.out << config::resolve_config_path(env) << "\n";
        return 0;
    }
    if (at(0) == "config" && at(1) == "github-app" && at(2) == "status") {
        io.out << (config::has_github_app_credentials(env) ? "configured\n" : "not configured\n");
        return 0;
    }
    if (at(0) == "config" && at(1) == "discord-webhook" && at(2) == "status") {
        io.out << (config::has_discord_webhook_url(env) ? "configured\n" : "not configured\n");
        return 0;
    }
    if (at(0) == "config" && at(1) == "discord-webhook" && at(2) == "set") {
        if (!has(args, "--stdin")) throw CliError("discord-webhook set requires --stdin.");
        config::write_discord_webhook_url(io.read_stdin(), env);
        io.out << "Discord webhook URL saved.\n";
        return 0;
    }
    if (at(0) == "config" && at(1) == "discord-webhook" && at(2) == "remove" && args.size() == 3) {
        config::remove_discord_webhook_url(env);
        io.out << "Discord webhook URL removed.\n";
        return 0;
    }
    if (at(0) == "config" && at(1) == "concordia-notice-token" && args.size() >= 3) {
        if (at(2) == "status") {
            io.out << (config::has_concordia_notice_token(env) ? "configured\n" : "not configured\n");
            return 0;
        }
        if (at(2) == "set") {
            if (!has(args, "--stdin")) throw CliError("concordia-notice-token set requires --stdin.");
            config::write_concordia_notice_token(io.read_stdin(), env);
            io.out << "Concordia notice token saved.\n";
            return 0;
        }
        if (at(2) == "remove" && args.size() == 3) {
            config::remove_concordia_notice_token(env);
            io.out << "Concordia notice token removed.\n";
            return 0;
        }
    }
    if (at(0) == "config" && at(1) == "service-link" && args.size() >= 3) {
        if (at(2) == "status") {
            io.out << (has_service_link_config(env) ? "configured\n" : "not configured\n");
            return 0;
        }
        if (at(2) == "set") {
            if (!has(args, "--stdin")) throw CliError("service-link set requires --stdin.");
            write_service_link_config(io.read_stdin(), env);
            io.out << "Service link configuration saved.\n";
            return 0;
        }
        if (at(2) == "remove" && args.size() == 3) {
            remove_service_link_config(env);
            io.out << "Service link configuration removed.\n";
            return 0;
        }
    }
    if (at(0) == "config" && at(1) == "github-app" && at(2) == "set") {
        const auto app_id = option(args, "--app-id");
        if (!app_id || app_id->empty() || !has(args, "--private-key-stdin")) {
            throw CliError("github-app set requires --app-id and --private-key-stdin.");
        }
        config::write_github_app_credentials(*app_id, io.read_stdin(), env);
        io.out << "GitHub App credentials saved.\n";
        return 0;
    }
    if (at(0) == "secret" && at(1) == "set") {
        if (args.size() < 4 || args[2].empty() || args[3].empty()) throw CliError("secret set requires webhook.<name> and URL.");
        config::write_webhook_secret(args[2], args[3], env);
        io.out << "Webhook secret saved.\n";
        return 0;
    }
    if (at(0) == "config" && at(1) == "github-app" && at(2) == "remove" && args.size() == 3) {
        config::remove_github_app_credentials(env);
        io.out << "GitHub App credentials removed.\n";
        return 0;
    }
    if (at(0) == "version" && at(1) == "show") {
        const auto repo = option(args, "--repo");
        io.out << read_local_version(repo ? *repo : node_path::cwd(), true) << "\n";
        return 0;
    }
    if (at(0) == "version" && at(1) == "set") {
        const auto repo = option(args, "--repo");
        if (args.size() < 3 || args[2].empty() || args[2].rfind("--", 0) == 0) {
            throw CliError("version set requires MAJOR.MINOR.PATCH.");
        }
        io.out << write_local_version(repo ? *repo : node_path::cwd(), args[2]) << "\n";
        return 0;
    }
    if (args[0] == "push") return run_push_command(args, env, io);
    if (args[0] == "guard-push") return run_guard_push(args, env, io);
    if ((args[0] != "serve" && args[0] != "ui") || args.size() != 1) {
        throw CliError("Unknown command '" + join_args(args) + "'.");
    }
    throw CliError("'revisor " + args[0] + "' stays on the Node server until stage 6 of spec/plan/native-migration.md.");
}

int main_utf8(const Args& args) {
    apply_session_hook_injection_strip();
    const Io io{std::cin, std::cout, std::cerr};
    int code = 1;
    try {
        check_db_role(args, Env::current());
        drop_db_credentials();
        // The merge repositories' place (mergeRepositoriesRoot) is the same for the server, the workers and the CLI.
        config::apply_merge_repositories_root_setting(config::read_settings(Env::current()));
        code = run(args, io);
    } catch (const js::ThrownError& error) {
        std::cout.flush();
        std::cerr << "Error: " << error.what() << "\n";
        code = 1;
    } catch (const std::exception& error) {
        std::cout.flush();
        std::cerr << "Error: " << error.what() << "\n";
        code = 1;
    }
    std::cout.flush();
    std::cerr.flush();
    return code;
}

} // namespace
} // namespace revisor::cli

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    revisor::cli::Args args;
    for (int i = 1; i < argc; ++i) {
        args.push_back(revisor::win32_text::to_utf8(argv[i]));
    }
    return revisor::cli::main_utf8(args);
}
#else
int main(int argc, char** argv) {
    return revisor::cli::main_utf8(revisor::cli::Args(argv + 1, argv + argc));
}
#endif
