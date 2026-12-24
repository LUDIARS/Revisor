// Domain: native-parity
// `revisor-native quiz`: the line protocol of the quiz parity test (stage 6). One JSON request per
// line ({ call, args }) answers { value } or { error }: the pure functions of src/quiz-*.mjs, and a
// QuizService on a temporary store with a fixed clock and a scripted auxiliary model.
#pragma once

namespace revisor::tools {

int run_quiz_protocol();

} // namespace revisor::tools
