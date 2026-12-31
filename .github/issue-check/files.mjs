// Looks into text files and ZIP files attached to a report. Everything stays in memory; nothing is written or run.
import { inflateRawSync, gunzipSync } from 'node:zlib';

export const LIMITS = { files: 5, download: 10 << 20, entries: 200, unpacked: 32 << 20, text: 6 << 20, ms: 20000 };
export const ATTACHED = /https:\/\/github\.com\/(?:user-attachments\/files\/\d+|[\w.-]+\/[\w.-]+\/files\/\d+)\/[^\s)<>"'\]]+/g;
const HOSTS = /^(?:github\.com|[\w-]+\.githubusercontent\.com|github-production-[\w-]+\.s3\.amazonaws\.com)$/;
const TEXT = /\.(?:txt|log|json|md|csv|ini|xml|ya?ml|cfg|out)$/i;

async function download(url, fetchFn) {
  for (let hop = 0; hop < 4; hop++) {
    const u = new URL(url);
    if (u.protocol !== 'https:' || !HOSTS.test(u.hostname)) return null;
    // No token is ever sent here.
    const r = await fetchFn(url, { redirect: 'manual', signal: AbortSignal.timeout(LIMITS.ms) });
    if (r.status >= 300 && r.status < 400) { const to = r.headers.get('location'); if (!to) return null; url = new URL(to, url).href; continue; }
    if (r.status !== 200 || Number(r.headers.get('content-length')) > LIMITS.download || !r.body) return null;
    const parts = []; let size = 0;
    for await (const c of r.body) { size += c.length; if (size > LIMITS.download) return null; parts.push(c); }
    return Buffer.concat(parts);
  }
  return null;
}

/** The names and the texts in a ZIP: { texts, complete }. Sizes in the ZIP are not believed; unpacking stops at the limit. */
export function unzip(buf) {
  const texts = []; let complete = true, room = LIMITS.unpacked;
  let end = buf.length - 22;
  while (end >= 0 && end > buf.length - 65600 && buf.readUInt32LE(end) !== 0x06054b50) end--;
  if (end < 0 || buf.readUInt32LE(end) !== 0x06054b50) return { texts, complete: false };
  const count = buf.readUInt16LE(end + 10); let p = buf.readUInt32LE(end + 16);
  if (count > LIMITS.entries) complete = false;
  for (let i = 0; i < Math.min(count, LIMITS.entries); i++) {
    if (p + 46 > buf.length || buf.readUInt32LE(p) !== 0x02014b50) return { texts, complete: false };
    const flags = buf.readUInt16LE(p + 8), method = buf.readUInt16LE(p + 10), packed = buf.readUInt32LE(p + 20), nl = buf.readUInt16LE(p + 28), at = buf.readUInt32LE(p + 42);
    const name = buf.toString('utf8', p + 46, p + 46 + nl);
    p += 46 + nl + buf.readUInt16LE(p + 30) + buf.readUInt16LE(p + 32);
    texts.push(name);
    if (name.endsWith('/')) continue;
    if (!TEXT.test(name) || flags & 1) { complete = false; continue; }
    try {
      const start = at + 30 + buf.readUInt16LE(at + 26) + buf.readUInt16LE(at + 28), raw = buf.subarray(start, start + packed);
      const data = method === 0 ? raw : method === 8 ? inflateRawSync(raw, { maxOutputLength: Math.max(1, room) }) : null;
      if (!data || data.length > room) { complete = false; continue; }
      room -= data.length;
      texts.push(data.toString('utf8'));
    } catch { complete = false; }
  }
  return { texts, complete };
}

/** Each line once, without its numbers in front: logs repeat themselves. */
function shorten(texts) {
  const seen = new Set(); let size = 0;
  for (const t of texts) for (const l of t.split(/\r?\n/)) {
    const k = l.replace(/^[\s\d[\]:.,TZ+-]+/, '').slice(0, 1000);
    if (k.length < 3 || seen.has(k)) continue;
    if ((size += k.length) > LIMITS.text) return { text: [...seen].join('\n'), complete: false };
    seen.add(k);
  }
  return { text: [...seen].join('\n'), complete: true };
}

/** Which attachments of a text name a game: { named: [url], unknown: number of files that could not be read fully }. */
export async function checkFiles(body, search, fetchFn = fetch) {
  const urls = [...new Set(body.match(ATTACHED) || [])], named = []; let unknown = Math.max(0, urls.length - LIMITS.files);
  for (const url of urls.slice(0, LIMITS.files)) {
    let texts = [], complete = true;
    try {
      const buf = await download(url, fetchFn);
      if (!buf) complete = false;
      else if (/\.zip$/i.test(url)) ({ texts, complete } = unzip(buf));
      else if (/\.gz$/i.test(url)) texts = [gunzipSync(buf, { maxOutputLength: LIMITS.unpacked }).toString('utf8')];
      else if (TEXT.test(url)) texts = [buf.toString('utf8')];
      else complete = false;
    } catch { complete = false; }
    const s = shorten(texts);
    if (search(s.text)) named.push(url);
    else if (!complete || !s.complete) unknown++;
  }
  return { named, unknown };
}
