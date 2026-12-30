// Run with node tests/member_submit_ui.js. No server or real deliveries.
const assert = require('node:assert/strict');
const {readFileSync} = require('node:fs');
const {resolve} = require('node:path');
const vm = require('node:vm');

async function check(path, field) {
  const html = readFileSync(resolve(__dirname, '..', path), 'utf8');
  const source = html.match(/<script>([\s\S]*?)<\/script>/)[1].replace('{{$id}}', '7');
  const button = {disabled: false};
  let submit, reply, calls = 0, reloads = 0;
  const form = {render() {}, on(event, fn) { submit = () => fn({field, elem: button}); }};
  const layer = {msg() {}, getFrameIndex() {}, close() {}};
  vm.runInNewContext(source, {
    layui: {form, layer, use(names, fn) { fn(); }},
    document: {getElementById() { return {}; }, querySelector() { return button; }},
    parent: {layer, layui: {table: {reloadData() { reloads++; }}}}, window: {},
    fetch() { calls++; return new Promise(resolve => { reply = result => resolve({json: () => ({result})}); }); }
  });
  for (const success of [false, true]) {
    const before = calls;
    assert.equal(submit(), false);
    assert.equal(submit(), false);
    assert.equal(calls, before + 1, path);
    reply(success);
    await new Promise(setImmediate);
    assert.equal(reloads, success ? 1 : 0, path);
  }
  // A successful response can arrive before the dialog finishes closing.
  submit();
  assert.equal(calls, 2, path);
}

(async () => {
  await check('template/member/user_balance.html', {type: '1', amount: '1.25'});
  await check('page/member/notify_send.html', {title: 'QA', content: 'test', memberIds: '7'});
  await check('page/member/mail_send.html', {subject: 'QA', content: 'test', memberIds: '7'});
  console.log('PASS member form duplicate submission and retry after rejection');
})().catch(e => { console.error(e); process.exitCode = 1; });
