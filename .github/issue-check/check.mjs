// Takes names of games out of issues, comments and pull request texts. Started by .github/workflows/issue-check.yml.
//
// An edit is not enough: GitHub keeps the old text of an edited issue for every reader. So a report with a name is
// 1. cleaned in place at once, 2. posted again by the bot without the name, 3. and the original is deleted.
// Only the account that owns the repository may delete issues (secret ISSUE_DELETE_KEY); without that key the original
// becomes an empty, locked page with the label "to delete". Comments: posted again and deleted, which needs no extra key.
//
// The log of a run is public: it never says what was found, only numbers.
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { openList, find, redact, aboutGame } from './match.mjs';
import { checkFiles } from './files.mjs';

export const LABEL = { ok: 'names ok', pending: 'name check', gone: 'to delete', about: 'about a game' };
const COLOUR = { [LABEL.ok]: ['0e8a16', 'The owner looked at it: the name check leaves this alone'], [LABEL.pending]: ['fbca04', 'The name check is not finished here'], [LABEL.gone]: ['b60205', 'Empty old copy, the owner can delete it'], [LABEL.about]: ['cccccc', 'About one game, not about the app'] };
const BOT = 'github-actions[bot]';
const PER_HOUR = 20, PER_DAY_RUN = 40, MOVE_COMMENTS = 30;

export const TEXT = {
  moved: (who) => `${who}thanks for the report. It named a game, and this project keeps names of games out of its pages, so this is a copy without the name. Please write anything further here, without names.`,
  about: (who) => `${who}thanks for writing. This report is about one game, and those are not read here (see CONTRIBUTING), so it is closed. This is a copy without the name.\n\nDoes the same thing happen in the menu, or with everything you start? Then just say so here, without names, and it will be looked at.`,
  file: '\n\nAn attached file named a game too, so its link is gone. A log is welcome once the names are taken out: please attach a cleaned one here.',
  wrong: '\n\nWas nothing here a game? Sorry! This was done by a small program. Say so here and the owner will look.',
  comment: (who) => `${who} wrote (names of games were taken out, please leave them out here):`,
  pull: (who) => `${who}a name of a game was taken out of this text. This project names no games, also not in titles, code and commits; please check those too. Thank you!`,
  stub: (n) => `This report continues in #${n}.`,
};

export function makeCheck({ api, look, owner, canDelete, deleteIssue, fetchFile = fetch, now = () => Date.now(), log = console.log }) {
  const search = (t, o) => find(t || '', look, o);
  const labels = (i) => (i.labels || []).map((l) => l.name ?? l);
  const mine = (x) => x.user?.login === BOT && x.user?.type === 'Bot';
  const skip = (x) => !x.user || x.user.type === 'Bot' || x.user.login.toLowerCase() === owner.toLowerCase();
  const mention = (x) => (x.user && x.user.login !== 'ghost' ? `@${x.user.login}, ` : '');
  const quiet = (t) => t.replace(/@(?=[A-Za-z0-9])/g, '@\u200b'); // the copy must not call other people again
  const cut = (t) => (t.length > 60000 ? t.slice(0, 60000) + '\n\n(cut)' : t);
  const made = new Set();
  async function label(n, ...names) {
    for (const l of names) if (!made.has(l)) { made.add(l); await api('POST', '/labels', { name: l, color: COLOUR[l][0], description: COLOUR[l][1] }, [422]); }
    await api('POST', `/issues/${n}/labels`, { labels: names });
  }

  async function clean(title, body, files) {
    const th = search(title, { title: true }), known = { known: th }; let bh = search(body, known), named = [], unknown = 0;
    if (files && body) ({ named, unknown } = await checkFiles(body, (t) => search(t, { log: true }).length > 0, fetchFile));
    if (unknown) log(`${unknown} attachment(s) could not be checked.`);
    const about = (th.length || bh.length) ? aboutGame(title, th, body, bh) : false;
    let text = body;
    for (const url of named) {
      const e = url.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
      text = text.replace(new RegExp(`!?\\[[^\\]\\n]*\\]\\(${e}\\)|${e}`, 'g'), '[attachment removed]');
    }
    if (named.length) bh = search(text, known);
    return { dirty: th.length + bh.length + named.length > 0, title: redact(title, th), body: redact(text, bh), about, file: named.length > 0 };
  }

  async function copies() { // what the bot posted lately, newest first
    const out = [];
    for (let p = 1; p <= 3; p++) { const l = await api('GET', `/issues?state=all&creator=${encodeURIComponent(BOT)}&sort=created&direction=desc&per_page=100&page=${p}`); out.push(...l); if (l.length < 100) break; }
    return out.filter(mine);
  }

  async function issue(i, { files = true, limit = PER_HOUR } = {}) {
    const has = labels(i);
    if (has.includes(LABEL.gone)) return finish(i, null);
    if (skip(i) || has.includes(LABEL.ok)) return 'left';
    const c = await clean(i.title, i.body || '', files);
    if (i.pull_request) {
      if (!c.dirty) return 'clean';
      await api('PATCH', `/issues/${i.number}`, { title: c.title, body: c.body });
      if (!(await api('GET', `/issues/${i.number}/comments?per_page=100`)).some((x) => mine(x) && x.body.includes('<!-- issue-check pull -->'))) await api('POST', `/issues/${i.number}/comments`, { body: `${TEXT.pull(mention(i))}${c.file ? TEXT.file : ''}\n\n<!-- issue-check pull -->` });
      return 'edited';
    }
    if (!c.dirty && !has.includes(LABEL.pending)) return 'clean';
    const about = c.about || has.includes(LABEL.about);
    if (c.dirty) {
      await api('PATCH', `/issues/${i.number}`, { title: c.title, body: c.body });
      await label(i.number, LABEL.pending, ...(about ? [LABEL.about] : []));
    }
    const old = await copies(), mark = `<!-- issue-check copy-of-${i.number} -->`;
    let copy = old.find((x) => x.body?.includes(mark));
    if (!copy) {
      if (old.filter((x) => now() - Date.parse(x.created_at) < 3600e3).length >= limit) return 'later'; // a flood: the daily run goes on
      const keep = has.filter((l) => !Object.values(LABEL).includes(l));
      if (about) await label(i.number, LABEL.about);
      const note = (about ? TEXT.about(mention(i)) : TEXT.moved(mention(i))) + (c.file ? TEXT.file : '') + TEXT.wrong;
      copy = await api('POST', '/issues', { title: c.title, labels: about ? [...keep, LABEL.about] : keep, body: `> ${note.replaceAll('\n', '\n> ')}\n\n---\n\n${cut(quiet(c.body))}\n\n${mark}` });
    }
    if (about && copy.state !== 'closed') await api('PATCH', `/issues/${copy.number}`, { state: 'closed', state_reason: 'not_planned' });
    // The answers below the original go along.
    if (i.comments) {
      const there = await api('GET', `/issues/${copy.number}/comments?per_page=100`);
      const all = (await api('GET', `/issues/${i.number}/comments?per_page=100`)).slice(0, MOVE_COMMENTS);
      for (const x of all) {
        const m = `<!-- issue-check comment-${x.id} -->`;
        if (there.some((y) => mine(y) && y.body.includes(m))) continue;
        const text = skip(x) ? x.body : (await clean('', x.body || '', files)).body;
        await api('POST', `/issues/${copy.number}/comments`, { body: `**${x.user?.login ?? 'someone'}** wrote:\n\n${cut(quiet(text))}\n\n${m}` });
      }
    }
    return finish(i, copy.number);
  }

  async function finish(i, to) {
    if (canDelete) {
      try { await deleteIssue(i.node_id); return 'moved'; } catch (e) { log('::warning::The original could not be deleted: ' + String(e.message).replace(/\s+/g, ' ').slice(0, 200)); }
    }
    if (to !== null) {
      await api('PATCH', `/issues/${i.number}`, { title: '[moved]', body: TEXT.stub(to), state: 'closed', state_reason: 'not_planned' });
      for (const x of await api('GET', `/issues/${i.number}/comments?per_page=100`)) await api('DELETE', `/issues/comments/${x.id}`, undefined, [404]);
      await label(i.number, LABEL.gone);
      await api('PUT', `/issues/${i.number}/lock`, { lock_reason: 'resolved' });
    }
    return 'waits';
  }

  /** kind: 'issues' (below an issue or a pull request) or 'pulls' (on a line of code). */
  async function comment(x, n, kind = 'issues', files = true) {
    if (skip(x)) return 'left';
    const c = await clean('', x.body || '', files);
    if (!c.dirty) return 'clean';
    const on = await api('GET', `/issues/${n}`, undefined, [404, 410]);
    if (!on) return 'gone';
    if (labels(on).includes(LABEL.ok)) return 'left';
    const mark = `<!-- issue-check comment-${x.id} -->`;
    const since = new Date(Date.parse(x.created_at) - 1000).toISOString();
    if (!(await api('GET', `/issues/${n}/comments?since=${since}&per_page=100`)).some((y) => mine(y) && y.body.includes(mark)))
      await api('POST', `/issues/${n}/comments`, { body: `${TEXT.comment(x.user.login === 'ghost' ? 'Someone' : '@' + x.user.login)}${c.file ? TEXT.file : ''}\n\n${cut(quiet(c.body)).replace(/^/gm, '> ')}\n\n${mark}` });
    await api('DELETE', `/${kind}/comments/${x.id}`, undefined, [404]);
    return 'moved';
  }

  /** Once a day: everything open, the comments of the last two days, and what was left unfinished. */
  async function daily() {
    const done = {}, seen = new Set(), count = (r) => { done[r] = (done[r] || 0) + 1; };
    const pages = async (path, max) => { const out = []; for (let p = 1; p <= max; p++) { const l = await api('GET', `${path}&per_page=100&page=${p}`); out.push(...l); if (l.length < 100) break; } return out; };
    const recent = now() - 2 * 86400e3, since = new Date(recent).toISOString();
    let failed = 0;
    const attempt = async (f) => { try { count(await f()); } catch (e) { failed++; log(`::warning::One item failed (${e.status || e.name}).`); } };
    const list = [];
    for (const l of [LABEL.gone, LABEL.pending]) list.push(...await pages(`/issues?state=all&labels=${encodeURIComponent(l)}`, 5));
    list.push(...await pages('/issues?state=open&sort=updated', 10));
    for (const i of list) if (!seen.has(i.number)) { seen.add(i.number); await attempt(() => issue(i, { files: Date.parse(i.updated_at) > recent, limit: PER_DAY_RUN })); }
    for (const x of await pages(`/issues/comments?since=${since}`, 5)) await attempt(() => comment(x, Number(x.issue_url.split('/').pop())));
    for (const x of await pages(`/pulls/comments?since=${since}`, 3)) await attempt(() => comment(x, Number(x.pull_request_url.split('/').pop()), 'pulls'));
    log('Done: ' + (Object.entries(done).map(([k, v]) => `${v} ${k}`).join(', ') || 'nothing to do'));
    return { ...done, failed };
  }
  return { issue, comment, daily };
}

// ---------------------------------------------------------------- the real GitHub

export function github({ token, repo, base = 'https://api.github.com', fetchFn = fetch }) {
  return async (method, path, body, fine = []) => {
    for (let n = 0; ; n++) {
      const r = await fetchFn(`${base}/repos/${repo}${path}`, { method, signal: AbortSignal.timeout(30000), headers: { authorization: `Bearer ${token}`, accept: 'application/vnd.github+json', 'x-github-api-version': '2022-11-28', 'user-agent': 'issue-check' }, body: body && JSON.stringify(body) });
      if (r.ok) return r.status === 204 ? null : r.json();
      if (fine.includes(r.status)) return null;
      const limited = r.status === 429 || (r.status === 403 && (r.headers.get('retry-after') || r.headers.get('x-ratelimit-remaining') === '0'));
      if (n < 3 && (limited || (r.status >= 500 && method !== 'POST'))) { await new Promise((s) => setTimeout(s, Math.min(60, Number(r.headers.get('retry-after')) || 5 * 2 ** n) * 1000)); continue; }
      throw Object.assign(new Error(`GitHub answered ${r.status} to ${method} ${path.split('?')[0]}`), { status: r.status });
    }
  };
}
export const deleter = ({ key, base = 'https://api.github.com', fetchFn = fetch }) => async (id) => {
  const r = await fetchFn(`${base}/graphql`, { method: 'POST', signal: AbortSignal.timeout(30000), headers: { authorization: `Bearer ${key}`, 'user-agent': 'issue-check' }, body: JSON.stringify({ query: 'mutation($id: ID!) { deleteIssue(input: { issueId: $id }) { clientMutationId } }', variables: { id } }) });
  const j = await r.json().catch(() => ({}));
  if (!r.ok || j.errors || !j.data?.deleteIssue) throw new Error(j.errors?.[0]?.message || `status ${r.status}`);
};

async function main() {
  const env = process.env, event = JSON.parse(readFileSync(env.GITHUB_EVENT_PATH, 'utf8')), name = env.GITHUB_EVENT_NAME;
  const daily = name === 'schedule' || name === 'workflow_dispatch', repo = env.GITHUB_REPOSITORY;
  const api = github({ token: env.GITHUB_TOKEN, repo, base: env.GITHUB_API_URL });
  const deleteIssue = deleter({ key: env.ISSUE_DELETE_KEY, base: env.GITHUB_API_URL });
  if (name === 'workflow_dispatch' && event.inputs?.what === 'test the key') {
    const t = await api('POST', '/issues', { title: 'Test of the delete key', body: 'This page should be gone in a moment.' });
    try { await deleteIssue(t.node_id); console.log('The key works: the test issue was made and deleted.'); } catch (e) { await api('PATCH', `/issues/${t.number}`, { state: 'closed' }); console.log(`::error::The key does not work. GitHub says: ${e.message}`); process.exitCode = 1; }
    return;
  }
  let look = () => -1, broken = '';
  try {
    if (!env.ISSUE_CHECK_KEY) throw new Error('The secret ISSUE_CHECK_KEY is missing.');
    look = openList(readFileSync(new URL('./names.bin', import.meta.url)), env.ISSUE_CHECK_KEY);
  } catch (e) { broken = e.message; console.log(`::warning::${e.message} Only game IDs and game files are looked for.`); }
  const check = makeCheck({ api, look, owner: repo.split('/')[0], canDelete: !!env.ISSUE_DELETE_KEY, deleteIssue });
  if (daily) {
    const r = await check.daily();
    // A red run sends the owner an e-mail. Runs started by a report never turn red.
    if (r.waits) console.log(`::error::${r.waits} old report(s) wait for the owner: open Issues, choose the label "to delete", open each and press "Delete issue" (bottom right). With a working ISSUE_DELETE_KEY this happens by itself.`);
    if (r.waits || r.failed || broken) process.exitCode = 1;
    return;
  }
  try {
    // Fresh from GitHub: the text in the event may be old by now.
    const gone = [404, 410], n = Number(event.issue?.number ?? event.pull_request?.number);
    if (name === 'issue_comment') { const x = await api('GET', `/issues/comments/${Number(event.comment.id)}`, undefined, gone); console.log(x ? await check.comment(x, n) : 'gone'); }
    else { const i = await api('GET', `/issues/${n}`, undefined, gone); console.log(i ? await check.issue(i) : 'gone'); }
  } catch (e) { console.log(`::warning::Not finished (${e.status || e.name}); the daily run tries again.`); }
}
if (process.argv[1] === fileURLToPath(import.meta.url)) await main();
