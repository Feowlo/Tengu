// SPDX-License-Identifier: GPL-3.0-or-later
// Takes the browser's part for tools/check-phone-file.sh: opens the page a phone gets, runs its own script and chooses a
// file. node tools/phone-page.js <address with key> <file>. One connection breaks off on the way: it has to go on.
const fs = require('fs'), vm = require('vm');
(async () => {
  const at = new URL(process.argv[2]), whole = fs.readFileSync(process.argv[3]);
  const page = await (await fetch(at.origin + at.pathname)).text();
  if (process.env.PAGE_OUT) fs.writeFileSync(process.env.PAGE_OUT, page);
  const script = page.slice(page.indexOf('<script>') + 8, page.lastIndexOf('</script>'));
  const words = Object.fromEntries([...page.matchAll(/data-(\w+)="([^"]*)"/g)].map(m => [m[1], m[2]]));
  const make = () => ({ on: {}, dataset: {}, classList: { add() {}, remove() {} }, addEventListener(k, f) { this.on[k] = f; } });
  const all = { send: make(), state: make(), bar: make(), file: make(), go: make() };
  all.state.dataset = words;
  let calls = 0;
  const context = vm.createContext({
    document: { getElementById: i => all[i] }, location: { hash: at.hash, pathname: at.pathname }, console,
    setInterval() {}, setTimeout, TextEncoder, crypto: globalThis.crypto,
    fetch: async (to, o = {}) => {
      if (++calls === 3) throw new Error('broken off');
      return fetch(at.origin + to, { ...o, headers: { ...o.headers, Origin: at.origin } });
    },
  });
  vm.runInContext(script, context);
  all.file.files = [{ name: 'mod-1.zip', size: whole.length, slice: (a, b) => ({ arrayBuffer: async () => whole.buffer.slice(whole.byteOffset + a, whole.byteOffset + b) }) }];
  await all.file.on.change();
  if (all.state.textContent !== words.done) { console.error(all.state.textContent); process.exit(1); }
})();
