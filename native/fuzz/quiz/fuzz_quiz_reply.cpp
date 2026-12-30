// Domain: service-quiz
// @spec SPEC-NATIVE-FUZZ
// Quiz replies of the models and answers from the page.
#include "common/js_json.hpp"
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "quiz/quiz.hpp"
#include "quiz/quiz_service.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    const lapilli::Json reply(text);
    fuzz::refuses<js::ThrownError>([&] { static_cast<void>(quiz::parse_quiz_reply(&reply)); });
    static_cast<void>(quiz::parse_time(text));
    static_cast<void>(quiz::is_quiz_date(&reply));
    lapilli::Json body;
    if (fuzz::refuses<js::ThrownError>([&] { body = js::parse_json(text); })) return 0;
    fuzz::refuses<js::ThrownError, quiz::QuizRequestError>([&] { static_cast<void>(quiz::validate_attempt(&body)); });
    fuzz::refuses<js::ThrownError, quiz::QuizRequestError>([&] { static_cast<void>(quiz::validate_questions(&body, std::nullopt)); });
    return 0;
}
