import { CLIENT_REQUEST_SOURCE } from "./ui-client-request.mjs";
import { renderPage } from "./ui-layout.mjs";

// @implements SPEC-SERVICE-QUIZ-API — Web で解く画面。正解は回答の送信後に採点結果としてだけ受け取る。

const BODY = `
  <section>
    <h2>サービス理解度クイズ</h2>
    <p class="note">デイリーは登録プロジェクトの設計資料から、マージ差分はマージリスク 100 のまま入った変更から、設計と実装方法を 10 問出します。回答はマージを止めません。</p>
    <div class="table-scroll">
      <table>
        <thead><tr><th>種類</th><th>タイトル</th><th>repository</th><th>状態</th><th>回答者</th><th>平均正解</th><th></th></tr></thead>
        <tbody id="quiz-rows"></tbody>
      </table>
    </div>
    <p id="quiz-empty" class="empty">クイズはまだありません。</p>
  </section>

  <section id="quiz-play" hidden>
    <h2 id="quiz-title"></h2>
    <form id="quiz-form">
      <div class="field"><label for="quiz-respondent">回答者名</label><input id="quiz-respondent" required maxlength="80"></div>
      <ol id="quiz-questions"></ol>
      <button type="submit">採点する</button>
      <p id="quiz-message" role="status"></p>
    </form>
    <div id="quiz-result" hidden>
      <h3 id="quiz-score"></h3>
      <ol id="quiz-result-list"></ol>
    </div>
  </section>
`;

const SCRIPT = `${CLIENT_REQUEST_SOURCE}
  const KIND_LABEL = { daily: 'デイリー', merge: 'マージ差分' };
  const STATUS_LABEL = { pending: '待機', generating: '生成中', ready: '出題中', failed: '失敗' };
  const CATEGORY_LABEL = { design: '設計', implementation: '実装' };
  let current = null;

  function cell(text) {
    const td = document.createElement('td');
    td.textContent = text == null ? '—' : String(text);
    return td;
  }

  function rememberedName() {
    try { return localStorage.getItem('revisor-quiz-respondent') || ''; } catch { return ''; }
  }

  function rememberName(name) {
    try { localStorage.setItem('revisor-quiz-respondent', name); } catch { /* per-viewer convenience only */ }
  }

  async function loadList() {
    const { quizzes } = await request('/api/quizzes?limit=50');
    const rows = document.getElementById('quiz-rows');
    rows.replaceChildren();
    document.getElementById('quiz-empty').hidden = quizzes.length > 0;
    for (const quiz of quizzes) {
      const tr = document.createElement('tr');
      tr.append(cell(KIND_LABEL[quiz.kind] || quiz.kind), cell(quiz.title), cell(quiz.repository),
        cell((STATUS_LABEL[quiz.status] || quiz.status) + (quiz.failure ? ' (' + quiz.failure.code + ')' : '')),
        cell(quiz.results.respondents), cell(quiz.results.averageCorrect));
      const action = document.createElement('td');
      if (quiz.status === 'ready') {
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = '解く';
        button.addEventListener('click', () => openQuiz(quiz.id));
        action.append(button);
      } else if (quiz.status === 'failed') {
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = '作り直す';
        button.addEventListener('click', async () => {
          try { await request('/api/quizzes/' + encodeURIComponent(quiz.id) + '/retry', { method: 'POST' }); }
          catch (error) { alert(error.message); }
          await loadList();
        });
        action.append(button);
      }
      tr.append(action);
      rows.append(tr);
    }
  }

  async function openQuiz(id) {
    const { quiz } = await request('/api/quizzes/' + encodeURIComponent(id));
    current = quiz;
    document.getElementById('quiz-play').hidden = false;
    document.getElementById('quiz-result').hidden = true;
    document.getElementById('quiz-message').textContent = '';
    document.getElementById('quiz-title').textContent = quiz.title;
    document.getElementById('quiz-respondent').value = rememberedName();
    const list = document.getElementById('quiz-questions');
    list.replaceChildren();
    for (const question of quiz.questions) {
      const item = document.createElement('li');
      const prompt = document.createElement('p');
      prompt.textContent = '[' + (CATEGORY_LABEL[question.category] || question.category) + '] ' + question.prompt;
      item.append(prompt);
      question.choices.forEach((choice, index) => {
        const label = document.createElement('label');
        label.className = 'check';
        const input = document.createElement('input');
        input.type = 'radio';
        input.name = 'q' + question.number;
        input.value = String(index);
        input.required = true;
        label.append(input, document.createTextNode(' ' + choice));
        item.append(label);
      });
      list.append(item);
    }
    document.getElementById('quiz-play').scrollIntoView();
  }

  document.getElementById('quiz-form').addEventListener('submit', async (event) => {
    event.preventDefault();
    if (!current) return;
    const respondent = document.getElementById('quiz-respondent').value.trim();
    const answers = current.questions.map((question) => {
      const checked = document.querySelector('input[name="q' + question.number + '"]:checked');
      return checked ? Number(checked.value) : -1;
    });
    if (answers.includes(-1)) {
      document.getElementById('quiz-message').textContent = 'すべての問題に答えてください。';
      return;
    }
    try {
      const { result } = await request('/api/quizzes/' + encodeURIComponent(current.id) + '/attempts', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ respondent, answers }),
      });
      rememberName(respondent);
      showResult(result);
      await loadList();
    } catch (error) {
      document.getElementById('quiz-message').textContent = error.message;
    }
  });

  function showResult(result) {
    document.getElementById('quiz-result').hidden = false;
    document.getElementById('quiz-score').textContent = result.correct + ' / ' + result.total + ' 問正解'
      + ' (設計 ' + result.byCategory.design.correct + '/' + result.byCategory.design.total
      + '・実装 ' + result.byCategory.implementation.correct + '/' + result.byCategory.implementation.total + ')'
      + (result.retake ? ' — 再挑戦' : '');
    const list = document.getElementById('quiz-result-list');
    list.replaceChildren();
    for (const entry of result.results) {
      const question = current.questions[entry.number - 1];
      const item = document.createElement('li');
      const head = document.createElement('p');
      head.textContent = (entry.correct ? '○ ' : '× ') + '正解: ' + question.choices[entry.answer]
        + (entry.correct ? '' : ' (あなたの回答: ' + question.choices[entry.chosen] + ')');
      const explanation = document.createElement('p');
      explanation.className = 'note';
      explanation.textContent = entry.explanation + ' — 根拠: ' + entry.evidence.join(', ');
      item.append(head, explanation);
      list.append(item);
    }
  }

  loadList().catch((error) => {
    document.getElementById('quiz-empty').hidden = false;
    document.getElementById('quiz-empty').textContent = error.message;
  });
`;

export function renderQuizPage(sessionToken) {
  return renderPage({
    sessionToken,
    title: "Revisor — クイズ",
    activeNav: "quizzes",
    bodyHtml: BODY,
    scriptSource: SCRIPT,
  });
}
