// Domain: native-parity
#include "tools/services_runner.hpp"

#include "cli/context.hpp"
#include "server/store_services.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"

#include "lapilli/json.hpp"

#include <iostream>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;

void send(const Json& message) {
    std::cout << lapilli::json::stringify(message) << "\n";
    std::cout.flush();
}

Json wire(const Json& value) {
    if (value.is_discarded()) {
        Json marker = Json::object();
        marker["$undefined"] = true;
        return marker;
    }
    Json copy = value;
    server::strip_undefined(copy);
    return copy;
}

} // namespace

int run_services_protocol() {
    std::string line;
    if (!std::getline(std::cin, line)) return 1;
    const Json start = Json::parse(line);
    lapilli::process::EnvList variables;
    const Json env_object = start.value("env", Json::object());
    for (const auto& [key, value] : env_object.items()) {
        if (value.is_string()) variables.emplace_back(key, value.get<std::string>());
    }
    const cli::Env env(std::move(variables));
    store::LocalPrStore state(env);
    store::JobStore jobs(env);
    server::StoreServicesOptions options;
    options.env = env;
    server::StoreServices services(state, jobs, std::move(options));
    Json ready = Json::object();
    ready["ready"] = true;
    send(ready);
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        const std::string name = message.value("call", std::string());
        Json args = message.value("args", Json::array());
        Json answer = Json::object();
        try {
            std::string identity;
            answer["value"] = wire(services.call(name, args, &identity));
            if (!identity.empty()) answer["identity"] = identity;
        } catch (const server::ServiceError& error) {
            Json failure = Json::object();
            failure["name"] = error.name();
            failure["message"] = error.what();
            if (error.status) failure["status"] = *error.status;
            if (!error.body.is_discarded()) failure["body"] = error.body;
            answer["error"] = std::move(failure);
        }
        send(answer);
    }
    jobs.close();
    state.close();
    return 0;
}

} // namespace revisor::tools
