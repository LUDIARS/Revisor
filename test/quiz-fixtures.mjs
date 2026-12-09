// Shared fixtures for the service-quiz tests.

export function validQuestion(index, category = index < 5 ? "design" : "implementation", evidence = ["spec/architecture.md"]) {
  return {
    category,
    prompt: `問題 ${index + 1}: この構成で状態を持つのはどこか`,
    choices: [`選択肢A${index}`, `選択肢B${index}`, `選択肢C${index}`, `選択肢D${index}`],
    answer: index % 4,
    explanation: `題材にそう書かれているため (${index + 1})`,
    evidence,
  };
}

export function validQuestions(evidence) {
  return Array.from({ length: 10 }, (_, index) => validQuestion(index, undefined, evidence));
}

export function readyQuiz(overrides = {}) {
  return {
    id: "daily-2026-12-10",
    kind: "daily",
    status: "ready",
    title: "デイリークイズ 2026-12-10",
    repository: "LUDIARS/Revisor",
    date: "2026-12-10",
    createdAt: "2026-12-10T00:00:00.000Z",
    questions: validQuestions(),
    ...overrides,
  };
}
