// 審査をチェーンとして追う、画面の側 (spec/interface/local-pr.md「今の実装」、 AIFormat protocol/chain-carriage.md)。
// 始まりは HTTPS、 続きは /v1/pr-events の WebSocket に相乗りする。 つながらない間は GET で読む。
// チェーンを返すのは C++ 版のサーバだけで、 Node 版では何も追わず、 今までどおりの表示になる。
// 普通の関数を正本とし、 ブラウザへは直列化して渡す (ほかの ui-* と同じ)。

/** RFC 9562 の UUID v4。 crypto.randomUUID は https か localhost の画面にしか無い。 */
export function newChainId(crypto) {
  const bytes = crypto.getRandomValues(new Uint8Array(16));
  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;
  const hex = [...bytes].map((byte) => byte.toString(16).padStart(2, '0')).join('');
  return [hex.slice(0, 8), hex.slice(8, 12), hex.slice(12, 16), hex.slice(16, 20), hex.slice(20)].join('-');
}

/**
 * PR ごとに一つのチェーンを追う。 send(message) は WebSocket へ送れたら真。 onChange(prId, ended) は、 見える物が
 * 変わるたびに呼ぶ。
 */
export function createReviewChains({ request, send, onChange, newId, schedule = setTimeout, now = Date.now, pollMs = 2000 }) {
  const reviews = new Map();
  let nextRequestId = 1;

  const pathOf = (review) => '/api/chains/' + review.chain + '/1';

  function isFollowed(review) {
    return reviews.get(review.prId) === review && review.state === 'pending';
  }

  /** 封筒には、 前に受け取った後に変わった単位だけが入る。 */
  function apply(review, envelope) {
    if (!isFollowed(review) || !envelope || envelope.chain !== review.chain || envelope.seq < review.seq) return;
    for (const row of envelope.trace || []) review.units.set(row.unit, row);
    review.seq = envelope.seq;
    review.heardAt = now();
    if (envelope.data) review.data = envelope.data;
    review.error = envelope.error || null;
    review.state = envelope.chainState;
    onChange(review.prId, review.state !== 'pending');
  }

  /** 続きを push で受ける。 WebSocket が無い間は読みに行く。 */
  function subscribe(review) {
    const requestId = nextRequestId++;
    review.requestId = null;
    if (send({ type: 'chain.read', requestId, chain: review.chain, call: '1', afterSeq: review.seq })) review.requestId = requestId;
    else poll(review);
  }

  function poll(review) {
    if (review.polling) return;
    review.polling = true;
    schedule(async () => {
      review.polling = false;
      if (!isFollowed(review) || review.requestId !== null) return;
      await read(review);
      if (isFollowed(review) && review.requestId === null) poll(review);
    }, pollMs);
  }

  async function read(review) {
    try {
      apply(review, await request(pathOf(review) + '?afterSeq=' + review.seq));
    } catch (error) {
      if (error.code === 'CHAIN_NOT_FOUND' || error.code === 'CHAIN_GONE') forget(review);
    }
  }

  function forget(review) {
    if (reviews.get(review.prId) !== review) return;
    reviews.delete(review.prId);
    onChange(review.prId, false);
  }

  /** `chain` を追う。 もう追っていれば何もしない。 */
  function follow(prId, chain, envelope) {
    const known = reviews.get(prId);
    if (known && known.chain === chain) return;
    const review = { prId, chain, seq: 0, state: 'pending', units: new Map(), data: null, error: null, requestId: null, polling: false, heardAt: 0 };
    reviews.set(prId, review);
    apply(review, envelope);
    if (isFollowed(review)) subscribe(review);
  }

  /** 審査をやり直す。 応答が届かなければ同じ chain で一度だけ出し直す (二重には始まらない)。 */
  async function start(prId) {
    const chain = newId();
    const options = {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ ctx: { chain, call: '1', unitLimit: 256 } }),
    };
    const path = '/api/local-prs/' + encodeURIComponent(prId) + '/retry';
    let answer;
    try {
      answer = await request(path, options);
    } catch (error) {
      if (error.refused) throw error;
      answer = await request(path, options);
    }
    if (answer.chainState) follow(prId, chain, answer);
  }

  function reviewOfRequest(requestId) {
    return [...reviews.values()].find((review) => review.requestId === requestId);
  }

  return {
    start,
    follow,
    get: (prId) => reviews.get(prId) || null,
    /** WebSocket から届いた chain. の種別。 */
    message(event) {
      const review = reviewOfRequest(event.requestId);
      if (!review) return;
      if (event.type !== 'chain.error') {
        apply(review, event.envelope);
        return;
      }
      review.requestId = null;
      if (event.code === 'CHAIN_NOT_FOUND' || event.code === 'CHAIN_GONE') forget(review);
      else poll(review);
    },
    connected() {
      for (const review of reviews.values()) if (isFollowed(review)) subscribe(review);
    },
    disconnected() {
      for (const review of reviews.values()) {
        review.requestId = null;
        if (isFollowed(review)) poll(review);
      }
    },
    /** PR の変化の知らせが来た。 同じ審査を別の画面も追うと push はそちらへ行くので、 しばらく届いていなければ読む。 */
    async changed(prId) {
      const review = reviews.get(prId);
      if (review && isFollowed(review) && now() - review.heardAt > 1000) await read(review);
    },
  };
}

/** 単位の木を、 表示の順の行にする。 DOM に触らない。 */
export function reviewProgressRows(review) {
  const LABELS = {
    queue: '順番待ち', workspace: '作業場所の用意', narrative: '変更の説明文', checks: '検査', leakage: '漏えいの走査',
    analysis: '構造の解析', head: '変更後の解析', baseline: '変更前の解析', tests: '登録テスト', setup: 'テスト前の検査と準備',
    security: '安全の走査', reviewer: 'LLM のレビュー', verdict: '判定', 'auto-merge': '自動マージ',
  };
  const STATES = {
    accepted: ['待機', 'idle'], running: ['実行中', 'warn'], succeeded: ['完了', 'ok'], failed: ['失敗', 'bad'],
    skipped: ['省略', 'idle'], cancelled: ['取消', 'idle'], timed_out: ['時間切れ', 'bad'],
  };
  const VERDICTS = { test_ok: ['合格', 'ok'], action_required: ['差し戻し', 'bad'], failed: ['審査の失敗', 'bad'] };
  const KINDS = { superseded: '新しい審査に置き換わりました', interrupted: '途中で止まりました' };
  const units = [...review.units.values()];
  const setup = units.find((row) => row.name === 'setup');
  const bundles = new Map((setup?.result?.bundles || []).map((bundle) => [bundle.key, bundle]));
  // 番号は始まった順に付く。 判定は検査と一緒に足されるので、 直下だけは流れの順に並べる。
  const FLOW = ['queue', 'workspace', 'narrative', 'checks', 'verdict', 'auto-merge'];
  const flow = new Map(units.filter((row) => row.unit.split('.').length === 2).map((row) => [Number(row.unit.split('.')[1]), FLOW.indexOf(row.name)]));
  const numbers = (unit) => unit.split('.').map((part, index) => (index === 1 ? flow.get(Number(part)) ?? FLOW.length : Number(part)));

  function labelOf(row) {
    if (row.name !== 'bundle') return LABELS[row.name] || row.name;
    const bundle = bundles.get(row.key);
    if (!bundle || bundle.names.length === 0) return 'テスト ' + row.key;
    return 'テスト ' + bundle.names[0] + (bundle.count > 1 ? ' ほか ' + (bundle.count - 1) + ' 件' : '');
  }

  function outcomeOf(row) {
    const result = row.result || {};
    if (row.error) return [KINDS[row.error.kind] || row.error.kind, 'bad'];
    if (row.name === 'queue' && row.status === 'running' && result.ahead > 0) return ['前に ' + result.ahead + ' 件', null];
    if (row.name === 'verdict' && VERDICTS[result.checkStatus]) return VERDICTS[result.checkStatus];
    if (row.name === 'auto-merge' && row.status === 'succeeded') return [result.merged ? 'マージ済み' : '見送り', result.merged ? 'ok' : 'idle'];
    if ((row.name === 'leakage' || row.name === 'security') && result.findings !== undefined) {
      return [result.findings + ' 件', result.findings > 0 || result.status === 'error' ? 'bad' : null];
    }
    if (result.total !== undefined) return [result.passed + ' / ' + result.total + ' 件合格', result.failed > 0 || result.status === 'error' ? 'bad' : null];
    if (row.name === 'analysis' && result.violations !== undefined) return ['違反 ' + result.violations + ' 件', result.gate === 'blocked' ? 'bad' : null];
    return ['', null];
  }

  return units
    .filter((row) => row.unit.includes('.'))
    .sort((left, right) => {
      const a = numbers(left.unit);
      const b = numbers(right.unit);
      for (let i = 0; i < Math.min(a.length, b.length); i += 1) if (a[i] !== b[i]) return a[i] - b[i];
      return a.length - b.length;
    })
    .map((row) => {
      const [state, tone] = STATES[row.status] || [row.status, 'idle'];
      const [detail, detailTone] = outcomeOf(row);
      const seconds = row.startedAt && row.finishedAt
        ? Math.round((Date.parse(row.finishedAt) - Date.parse(row.startedAt)) / 1000) : null;
      return { depth: row.unit.split('.').length - 2, label: labelOf(row), state, tone: detailTone || tone, detail, seconds };
    });
}

export const PR_CHAIN_SOURCE = [newChainId, createReviewChains, reviewProgressRows].map((fn) => fn.toString()).join('\n') + '\n';
