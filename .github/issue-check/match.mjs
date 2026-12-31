// Finds names of games in a text and takes them out.
// The list (names.bin) holds no names: only keyed hashes, made with a key that is not in this repository.
import { createHmac } from 'node:crypto';

export const CLASSES = ['strong', 'phrase', 'coined', 'word', 'everyday', 'foreign', 'short', 'cjk', 'fuzzy'];
const MAGIC = 'ICN1';
const MAX_WORDS = 14, MAX_CHARS = 24;
const CJK = /[\p{sc=Han}\p{sc=Hiragana}\p{sc=Katakana}\p{sc=Hangul}\p{sc=Thai}ー]/u;

// ---------------------------------------------------------------- words

const FOLD = { ß: 'ss', ø: 'o', æ: 'ae', œ: 'oe', ł: 'l', đ: 'd', ð: 'd', þ: 'th', ı: 'i' };
export const norm = (s) => s.normalize('NFKD').replace(/[\p{M}\p{Cf}'’‘ʼ`´]/gu, '').toLowerCase()
  .replace(/[ßøæœłđðþı]/g, (c) => FOLD[c]).replace(/ς/g, 'σ');

/** Splits a text into words: { n: normalised, s: start, e: end, cjk }. A character of a script without spaces is a word. */
export function words(text) {
  const t = text.replace(/%[0-9A-Fa-f]{2}/g, '   ').replace(/[™®©℠]/g, ' ');
  const out = [];
  for (const m of t.matchAll(/[\p{L}\p{M}\p{N}\p{Cf}'’‘ʼ]+/gu)) {
    for (const p of m[0].matchAll(/[\p{sc=Han}\p{sc=Hiragana}\p{sc=Katakana}\p{sc=Hangul}\p{sc=Thai}ー]\p{M}*|\p{N}+|(?:(?!\p{N}|[\p{sc=Han}\p{sc=Hiragana}\p{sc=Katakana}\p{sc=Hangul}\p{sc=Thai}ー]).)+/gsu)) {
      const n = norm(p[0]);
      if (!n) continue;
      const s = m.index + p.index;
      const w = { n, s, e: s + p[0].length, cjk: CJK.test(p[0]) };
      const poss = p[0].match(/['’‘ʼ]s$/i);
      if (poss) { w.alt = norm(p[0].slice(0, -2)); w.altE = w.e - 2; }
      out.push(w);
    }
  }
  return out;
}

const SOUNDS = [['ph', 'f'], ['ck', 'k'], ['c', 'k'], ['q', 'k'], ['z', 's'], ['x', 'ks'], ['w', 'v']];
/** A rough form of two or more words that survives a wrong vowel, a doubled letter or two swapped ones. '' = too little to go by. */
export function rough(list) {
  if (list.length < 2 || list.length > 8) return '';
  let weight = 0;
  const parts = list.map((n) => {
    if (n.length <= 3 || !/^[a-z]+$/.test(n)) { if (/^\d/.test(n)) weight += 1; return n; }
    let r = n;
    for (const [a, b] of SOUNDS) r = r.replaceAll(a, b);
    r = r[0] + [...new Set(r.slice(1).replace(/[aeiouyh]/g, ''))].sort().join('');
    weight += r.length;
    return r;
  });
  return weight >= 6 ? parts.join('|') : '';
}

// ---------------------------------------------------------------- the list

export const hash = (key, s) => createHmac('sha256', key).update(s).digest('latin1').slice(0, 8);

/** entries: Map normalised name ('~' + rough form) -> class number. */
export function pack(entries, key) {
  const groups = CLASSES.map(() => []);
  for (const [n, c] of entries) groups[c].push(Buffer.from(hash(key, n), 'latin1'));
  const head = Buffer.alloc(4 + 8 + 4 * CLASSES.length);
  head.write(MAGIC, 'latin1');
  head.write(hash(key, '#check'), 4, 'latin1');
  groups.forEach((g, i) => head.writeUInt32LE(g.length, 12 + 4 * i));
  return Buffer.concat([head, ...groups.flatMap((g) => g.sort(Buffer.compare))]);
}

export function openList(buf, key) {
  if (buf.toString('latin1', 0, 4) !== MAGIC) throw new Error('The list of names is damaged.');
  if (buf.toString('latin1', 4, 12) !== hash(key, '#check')) throw new Error('The key ISSUE_CHECK_KEY does not belong to this list of names.');
  const map = new Map();
  let at = 12 + 4 * CLASSES.length;
  CLASSES.forEach((_, c) => {
    for (let n = buf.readUInt32LE(12 + 4 * c); n > 0; n--, at += 8) map.set(buf.toString('latin1', at, at + 8), c);
  });
  const cache = new Map();
  return (s) => {
    let c = cache.get(s);
    if (c === undefined) {
      c = map.get(hash(key, s)) ?? -1;
      if (cache.size > 400000) cache.clear();
      cache.set(s, c);
    }
    return c;
  };
}

// ---------------------------------------------------------------- second signs, for names that are also ordinary words

const set = (s) => new Set(s.split(/\s+/).map(norm));
const GAME = set('game games title jeu spiel spiels juego gioco jogo spel spil spill gra gre gry igra игра игре игру игры гра грі гру παιχνιδι משחק המשחק במשחק למשחק لعبة اللعبة oyun oyunu permainan hra hre hru jatek joc jocul peli pelin');
const PLAY = set('play playing played plays spiele spielen gespielt zocke jouer joue jouant jugar jugando juego giocare giocando jogar jogando spelar spiller spelen gram grac играю играть играл граю משחק משחקת לשחק שיחקתי');
const BOOT = set('launch launching launched start starting started boot booting booted run running ran load loading loaded open opening opened install installing installed starte starten lancer lance iniciar abrir avviare запускаю запустить מפעיל להפעיל הפעלתי');
const LINK = set('called named the my like das le la el il o jogo and');
const UI = set('button buttons menu menus key keys screen screens option options setting settings tab tabs panel page pages mode modes bar icon icons section list row column stick pad center centre c v z alt shift plus font file folder theme colour color music sound track app apps');
const GERMAN = set('der die das und ist nicht ich wenn ein eine mit auf im nach beim wird den dem');
const FAIL = 'crash\\w*|freez\\w*|froze\\w*|hang(?:s|ing)?|hung|stutter\\w*|lag(?:s|gy|ging)?|fps|framerate|frame rate|black screens?|slowdowns?|softlocks?|glitch\\w*|flicker\\w*|sturzt|absturz\\w*|ruckelt|plante?|se cierra|se bloquea|вылетает|зависает|тормозит|קורס|נתקע|תקוע|לא עולה|לא נפתח';
const AFTER = new RegExp(`^(?:(?:also|always|still|just|often|sometimes|randomly|constantly|now|then|has|have|had|having|is|are|it|really|very|keeps?|will|gets?|with|the|a|game|suddenly|immediately|instantly|and|only|ne) )*(?:(?:${FAIL}|low|slow|unplayable|playable|runs?|running|boots?|broken)(?: |$)|(?:does|do|did|will|can|is|wont|doesnt|didnt|cant|cannot|isnt|dont)(?: not)? (?:even |properly )?(?:start|boot|launch|load|run|open|work|starting|booting|launching|loading|working|playable)\\b|(?:fails|refuses|failed) to|startet nicht|ne (?:se )?(?:lance|demarre)|no (?:arranca|inicia|abre)|non (?:parte|si avvia)|не (?:запускается|работает))`, 'u');
const BEFORE = new RegExp(`(?:^| )(?:${FAIL}|stuck|slow|sluggish|unplayable|performance|speed|bad graphics|graphics|missing textures?|textures?|shadows?)(?: \\S+){0,2} (?:in|on|of|with|for|during|when|while|as|every time|whenever|bei|dans|en|в|ב)(?: (?:i|you|we|the|my|starting|start|launching|launch|playing|play|loading|load|opening|open|booting|boot|running|run|game|title|called|of))*$`, 'u');
const QUOTES = /["“”„«»「」『』‹›‚‘]/u;

const capital = (text, w) => { const c = String.fromCodePoint(text.codePointAt(w.s)); return c !== c.toLowerCase(); };
const gapOf = (text, a, b) => text.slice(a.e, b.s);
const ends = (gap) => /[\n\r|]|[.!?。!?]\s/u.test(gap);

function signs(text, ws, i, j, german) {
  const a = ws[i], b = ws[j];
  let from = i, to = j;
  while (from > 0 && i - from < 40 && !ends(gapOf(text, ws[from - 1], ws[from]))) from--;
  while (to < ws.length - 1 && to - j < 40 && !ends(gapOf(text, ws[to], ws[to + 1]))) to++;
  const before = ws.slice(from, i), after = ws.slice(j + 1, to + 1);
  const p1 = before.at(-1), p2 = before.at(-2), next = after[0];
  const cap = ws.slice(i, j + 1).every((w, k) => (k && w.n.length < 4) || capital(text, w) || /^\d/.test(w.n)) && capital(text, a);
  const quoted = (QUOTES.test(text[a.s - 1] || '') && /["“”»«」』›‹’‘]/u.test(text[b.altUsed ? b.altE : b.e] || '')) || (text[a.s - 1] === "'" && text.slice(a.s, b.e + 1).endsWith("'"));
  const ui = (next && UI.has(next.n)) || (p1 && UI.has(p1.n) && !GAME.has(p1.n));
  const others = [...before, ...after].filter((w) => w.n.length > 3 && !w.cjk);
  const headline = others.length > 1 && others.filter((w) => capital(text, w)).length > others.length / 2;
  const plainGap = p1 && /^ $/.test(gapOf(text, p1, a));
  const mid = cap && plainGap && !german && !headline && !ui && !capital(text, p1) && !(next && capital(text, next) && /^ $/.test(gapOf(text, b, next)));
  // "Two Words" with a capital inside a sentence that is not a headline: the second capital is the sign.
  const camel = /\p{Ll}\p{Lu}/u.test(text.slice(a.s, b.e));
  const pair = camel || j > i && cap && b.n.length > 2 && capital(text, b) && !german && !headline && !ui && !(next && capital(text, next) && /^ $/.test(gapOf(text, b, next)));
  const pre = before.slice(-7).map((w) => w.n).join(' '), post = after.slice(0, 9).map((w) => w.n).join(' ');
  const near = (S) => (p1 && S.has(p1.n)) || (p2 && LINK.has(p1.n) && S.has(p2.n));
  const fail = !ui && (AFTER.test(post) || BEFORE.test(pre));
  const id = [...before.slice(-4), ...after.slice(0, 4)].some((w) => /^0[14]00/.test(w.n) || /^0[14]00/.test(text.slice(w.s, w.s + 4)) && /^[0-9a-f]{16}/i.test(text.slice(w.s, w.s + 16)));
  const loud = /^[^\p{Ll}]{2,}$/u.test(text.slice(a.s, b.e)); // AN ORDINARY WORD in capitals is only loud
  return { cap, loud, quoted, mid, pair, ui, game: near(GAME) && !ui, play: near(PLAY) && !ui, boot: near(BOOT) && !ui, fail, id };
}

function counts(c, x, log) {
  if (c === 0) return true;
  if (c === 8) return !log;
  if (c === 7) return x.quoted || x.id || x.run;
  if (x.id || (x.whole && (c === 1 || c === 2 || c === 6))) return true;
  if (log) return x.quoted && x.cap && (c === 1 || c === 2);
  if (x.quoted) return c !== 4 || (x.cap && !x.loud);
  switch (c) {
    case 1: return x.mid || x.pair || x.game || x.play || (x.cap && (x.boot || x.fail));
    case 2: return x.cap || x.game || x.play || x.boot || x.fail;
    case 3: return x.mid || x.game || x.play || x.fail || (x.cap && x.boot);
    case 4: return (x.mid && !x.loud) || (x.cap && (x.game || x.play || x.boot || x.fail));
    case 5: return x.game || x.play || (x.cap && x.boot) || x.fail;
    case 6: return x.game || x.play || x.boot || x.fail;
  }
  return false;
}

// ---------------------------------------------------------------- numbers and files of games

// 0100000000000000-0100000000FFFFFF are parts of the system, not games.
const ID = /(?<![0-9a-z])(?:0x)?0[14]00(?!0{4}|0{5}[0-9a-f]{7})[0-9a-f]{12}(?![0-9a-z])/gi;
const ID_NEAR = /(?:title|program|application|app)[ _-]?id\W{0,4}(?:0x)?(0[14](?!0{8})[0-9a-f]{14})(?![0-9a-z])/gi;
const FILE_ID = /[^\n\r"'<>|/\\()]{0,120}(?<![0-9a-z])0[14]00(?!0{8})[0-9a-f]{12}(?![0-9a-z])[^\s"'<>|/\\()]{0,80}?\.(?:nsp|xci|nsz|xcz|nca|zip|txt|log|7z|rar|png|jpe?g|mp4|bin|dat)\b/gi;
const GAMEFILE = /[^\s"'<>|/\\()[\]]+\.(?:nsp|xci|nsz|xcz)\b/gi;
const PLAINFILE = /^(?:game|title|test|file|name|example|update|dlc|base|app|homebrew|x|xx+|my-?game|foo|a|b|1)?\.\w+$/i;
const URL_ = /https?:\/\/[^\s)<>"\]]+/gi;

// ---------------------------------------------------------------- search

/** All names in a text: [{ s, e, kind, fail }], in order, not overlapping. log = a log file (no guessing by sentences);
 *  title = a report's title; known = hits of the title, whose names are certain in the text too. */
export function find(text, look, { log = false, title = false, known = [] } = {}) {
  const hits = [];
  const push = (s, e, kind, extra) => hits.push({ s, e, kind, ...extra });
  for (const m of text.matchAll(FILE_ID)) {
    // The name before the number in "Some Name [0100...][v0].nsp"; not the sentence before it.
    const lead = m[0].match(/^(.*?)[[({]?\s*0[14]00/is)[1];
    const cut = lead.trim().split(/\s+/).length > 8 || /[:;,]\s/.test(lead) ? m[0].search(/\S*0[14]00[0-9a-f]{12}/i) : m[0].search(/\S/);
    push(m.index + cut, m.index + m[0].length, 'file');
  }
  for (const m of text.matchAll(ID)) push(m.index, m.index + m[0].length, 'id');
  for (const m of text.matchAll(ID_NEAR)) push(m.index + m[0].length - m[1].length, m.index + m[0].length, 'id');
  for (const m of text.matchAll(GAMEFILE)) if (!PLAINFILE.test(m[0])) push(m.index, m.index + m[0].length, 'file');

  const ws = words(text);
  const german = ws.filter((w) => GERMAN.has(w.n)).length >= 3;
  const urls = [...text.matchAll(URL_)].map((m) => [m.index, m.index + m[0].length]);
  const code = [...text.matchAll(/^(`{3,}|~{3,})[^\n]*\n[\s\S]*?(?:^\1|$(?![\s\S]))/gm)].map((m) => [m.index, m.index + m[0].length]); // pasted logs
  const inCode = (p) => code.some(([a, b]) => p >= a && p < b);
  const inUrl = (p) => urls.some(([a, b]) => p >= a && p < b);
  const sure = new Map(known.filter((h) => h.name).map((h) => [h.name, true])), maybe = [];
  for (let i = 0; i < ws.length; i++) {
    let joined = '', best = null;
    const max = ws[i].cjk ? MAX_CHARS : MAX_WORDS;
    for (let j = i; j < ws.length && j - i < max; j++) {
      if (j > i) {
        const gap = gapOf(text, ws[j - 1], ws[j]);
        if (gap.length > 5 || /[\n\r|<>=/\\]/.test(gap)) break;
      }
      const w = ws[j];
      for (const [tail, end] of w.alt ? [[w.n, w.e], [w.alt, w.altE]] : [[w.n, w.e]]) {
        const name = joined + tail;
        if (name.length < 2) continue;
        let c = look(name);
        if (c < 0 && i === j && /^[\u05d1\u05d4\u05d5\u05db\u05dc\u05de\u05e9]/.test(name) && name.length > 4) c = look(name.slice(1)); // Hebrew: "in", "the", "and" are part of the word
        if (c < 0) continue;
        w.altUsed = end !== w.e;
        if (c === 2 && j > i) c = 1; // "Dead Zone" is not the coined word "Deadzone"
        const x = signs(text, ws, i, j, german);
        x.whole = title && j === ws.length - 1 && ws.slice(0, i).every((q) => q.n === 'bug' || q.n === 'feature');
        if (c === 7) x.run = name.length >= 4 && !(CJK.test(text[ws[i].s - 1] || '') && sameScript(text[ws[i].s - 1], text[ws[i].s])) && !(CJK.test(text[end] || '') && sameScript(text[end], text[end - 1]));
        const url = inUrl(ws[i].s) || inCode(ws[i].s);
        if (counts(c, x, log || url)) best = { i, j, e: end, c, name, x };
        else if (!log && !url && !best) maybe.push({ s: ws[i].s, e: end, name, c, x });
      }
      joined += w.n;
      if (!log && !w.cjk && j > i && (!best || best.j < j)) {
        const r = rough(ws.slice(i, j + 1).map((q) => q.n));
        if (r && look('~' + r) === 8 && !inUrl(ws[i].s) && !inCode(ws[i].s)) best = { i, j, e: w.e, c: 8, name: joined, x: signs(text, ws, i, j, german) };
      }
    }
    if (best) {
      push(ws[i].s, best.e, 'name', { fail: best.x.fail, name: best.name });
      sure.set(best.name, best.x.cap || !!sure.get(best.name));
      i = best.j;
    }
  }
  // A name that was certain once is the same name the other times (an ordinary word only when it is written with a capital).
  for (const m of maybe) if (sure.has(m.name) && (m.c === 2 || m.c === 6 || (m.x.cap && sure.get(m.name) && !m.x.ui))) push(m.s, m.e, 'name', { fail: m.x.fail });

  hits.sort((a, b) => a.s - b.s || b.e - a.e);
  const out = [];
  for (const h of hits) {
    const u = urls.find(([a, b]) => h.s >= a && h.s < b);
    const n = u ? { ...h, s: u[0], e: Math.max(u[1], h.e), kind: 'link' } : { ...h };
    const l = out.at(-1);
    if (l && n.s < l.e) { l.e = Math.max(l.e, n.e); l.fail ||= n.fail; if (n.kind === 'link') { l.s = Math.min(l.s, n.s); l.kind = 'link'; } } else out.push(n);
  }
  return out;
}
const sameScript = (a, b) => ['Han', 'Hiragana', 'Katakana', 'Hangul', 'Thai'].some((s) => { const r = new RegExp(`[\\p{sc=${s}}ー]`, 'u'); return r.test(a) && r.test(b); });

const WORD = { name: '[game]', id: '[game ID]', file: '[game file]', link: '[link removed]' };
export function redact(text, hits) {
  let out = '', at = 0;
  for (const h of hits) { out += text.slice(at, h.s) + WORD[h.kind]; at = h.e; }
  return (out + text.slice(at)).replace(/\[game\](?:[ :,–-]{1,3}\[game\])+/g, '[game]');
}

/** Is the report about a game (true), or does it only mention one? */
export function aboutGame(title, titleHits, body, bodyHits) {
  if (titleHits.length) return true;
  if (bodyHits.some((h) => h.fail)) return true;
  let at = 0, all = 0, named = 0;
  for (const s of body.split(/(?<=[.!?。])\s+|\n+/)) {
    const p = body.indexOf(s, at);
    at = p + s.length;
    if (!/[\p{L}]{2}.*\s*[\p{L}]{2}/u.test(s) || /^\s*(#{1,6} |- \[[ xX]\]|_No response_)/.test(s) || s.trim().length < 12) continue;
    all++;
    if (bodyHits.some((h) => h.s >= p && h.s < at)) named++;
  }
  return named >= 3 && named * 2 >= all;
}
