// Domain: service-link
// The other services beside a running `revisor-native serve` (tests/serve/service-link.mjs): a fake Cernere and one
// caller per service named on the command line, all with keys thrown away at the end. The first line it prints holds
// what `serve` needs. Then each line of the input, {service, operation, params}, is called, and the answer printed. With
// a `chain` it is started as that chain, and its end is printed.
#include "fake_cernere.hpp"

#include <iostream>
#include <map>
#include <memory>

using portus::Json;

int main(int argc, char** argv) {
    try {
        const revisor::test::ThrowawayKey key;
        revisor::test::FakeCernere cernere(key.fingerprint());
        const std::string name = revisor::test::unique_name("revisor");
        std::map<std::string, std::unique_ptr<revisor::test::Caller>> callers;
        for (int i = 1; i < argc; ++i) {
            auto caller = std::make_unique<revisor::test::Caller>(argv[i], key.fingerprint(), name);
            cernere.allow(argv[i], caller->key.fingerprint());
            callers.emplace(argv[i], std::move(caller));
        }
        Json workers = Json::array();
        for (const auto& [service, caller] : callers) {
            if (service.starts_with("concordia_worker_")) workers.push_back(service);
        }
        const Json config = Json::object({{"workers", std::move(workers)},
                                          {"privateKey", key.pem()}, {"cernereKeys", Json::array({cernere.fingerprint()})},
                                          {"clientId", cernere.client_id}, {"clientSecret", cernere.client_secret}});
        std::cout << Json::object({{"config", config}, {"fingerprint", key.fingerprint()}, {"name", name}, {"cernereName", cernere.local_name}}).dump() << std::endl;
        std::string line;
        while (std::getline(std::cin, line)) {
            const Json request = Json::parse(line);
            const std::string service = request.at("service").as_string();
            const revisor::test::Caller& caller = *callers.at(service);
            if (const Json* chain = request.find("chain")) {
                const Json end = caller.follow(static_cast<std::uint16_t>(request.at("operation").as_number()), request.at("params"), chain->as_string(),
                                               [&] { return cernere.token(service, "revisor", caller.key.fingerprint()); });
                std::cout << end.dump() << std::endl;
                continue;
            }
            const celeritas::Answer answer = caller.call_once_known(
                {.operation = static_cast<std::uint16_t>(request.at("operation").as_number()), .contract_version = 1,
                 .service_auth = cernere.token(service, "revisor", caller.key.fingerprint()), .params = revisor::test::encoded(request.at("params"))});
            Json out = Json::object();
            if (answer.body) out.set("body", *answer.body);
            else if (answer.refused) out.set("code", static_cast<int>(answer.refused->code));
            else out.set("lost", answer.reason);
            std::cout << out.dump() << std::endl;
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "link peer: " << error.what() << "\n";
        return 1;
    }
}
