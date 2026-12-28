// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
// Opt-in end-to-end client for UECling.ScriptBlueprint.MCP in a disposable project.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { createInterface } from 'node:readline';
import { setTimeout as sleep } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';

const [project, pid, token, log, mode] = process.argv.slice(2);
assert.ok(/^[A-F0-9]{32}$/.test(token) && /^\d+$/.test(pid) && ['create', 'reopen'].includes(mode));
const signal = join(dirname(resolve(project)), 'Saved', 'Automation', 'UEClingMCP', token);
const folder = '/Game/ClingMCP_' + token;
const actor = folder + '/BP_Actor_' + token.slice(0, 10);
const other = folder + '/BP_Consumer';
const native = folder + '/BP_Native_' + token.slice(0, 10);
const derived = native + '_Child';
const withNative = process.argv.includes('--native');
const bridge = fileURLToPath(new URL('./bridge.mjs', import.meta.url));
const clients = [];
const deadline = Date.now() + 155000;
async function waitFor(marker) {
  while (Date.now() < deadline) {
    if (existsSync(log) && readFileSync(log, 'utf8').includes(marker)) return;
    await sleep(150);
  }
  throw new Error('Timed out waiting for ' + marker);
}

async function client(write) {
  const p = spawn(process.execPath, [bridge, '--project', project, ...(write ? ['--write'] : [])],
    { stdio: ['pipe', 'pipe', 'inherit'], windowsHide: true });
  clients.push(p);
  const lines = createInterface({ input: p.stdout })[Symbol.asyncIterator]();
  let sequence = 0;
  async function rpc(method, params = {}) {
    const id = ++sequence;
    p.stdin.write(JSON.stringify({ jsonrpc: '2.0', method, params, id }) + '\n');
    const { value, done } = await lines.next();
    assert.ok(!done, 'Unexpected end of MCP stream');
    const reply = JSON.parse(value);
    assert.equal(reply.id, id);
    assert.ok(!reply.error, JSON.stringify(reply.error));
    return reply.result;
  }
  const info = await rpc('initialize', { protocolVersion: '2025-11-25' });
  assert.equal(info.serverInfo.name, 'uecling-script-blueprints');
  p.stdin.write(JSON.stringify({ jsonrpc: '2.0', method: 'notifications/initialized' }) + '\n');
  const names = (await rpc('tools/list')).tools.map(t => t.name);
  assert.equal(names.length, write ? 9 : 4);
  let instance_id;
  async function call(name, args = {}, expectedError = '') {
    const result = await rpc('tools/call', { name, arguments: { ...(instance_id ? { instance_id } : {}), ...args } });
    const reply = result.structuredContent;
    assert.equal(result.isError, !!expectedError, JSON.stringify(reply));
    if (expectedError) assert.equal(reply.code, expectedError);
    if (instance_id && !expectedError) assert.equal(reply.instance_id, instance_id);
    console.log(JSON.stringify({ tool: name, asset: args.asset, job_id: reply.job_id, state: reply.state,
      code: reply.code, revision: reply.revision, class_path: reply.class_path, error: reply.diagnostics?.slice(0, 300) }));
    return reply;
  }
  const editor = (await call('sbp_instances')).instances.find(row => row.pid === Number(pid));
  assert.ok(editor, 'Target PID was not advertised for the selected project');
  assert.equal(editor.writable, write && mode === 'create');
  instance_id = editor.instance_id;
  console.log(JSON.stringify(editor));
  await call('sbp_list', { instance_id: 'F'.repeat(32) }, 'editor_unavailable');
  return call;
}

function at(doc) {
  return { asset: doc.asset, expected_revision: doc.revision };
}

async function exercise() {
  await waitFor('ClingMCPProbe ready ' + token);
  const ro = await client(false);
  const call = await client(true);
  const initial = await ro('sbp_list', { folder });
  if (mode === 'reopen') {
    assert.ok(initial.assets.includes(other) && initial.assets.includes(actor));
    if (withNative) {
      assert.ok(initial.assets.includes(native) && initial.assets.includes(derived));
      const subtype = await ro('sbp_read', { asset: derived });
      assert.ok(subtype.has_live_binding && !subtype.dirty);
      const files = await ro('sbp_read', { asset: native });
      assert.equal(files.format, 'native');
      assert.equal(subtype.base_class, files.parent_class);
      assert.ok(!files.has_draft && !files.dirty && files.has_live_binding && files.implementation.includes('return 43;'));
      await call('sbp_compile', { ...at(files), publish_files: true }, 'read_only');
    }
    const doc = await ro('sbp_read', { asset: other });
    assert.ok(!doc.has_draft && !doc.dirty && doc.source.includes('Value + 2'));
    await call('sbp_write_draft', { ...at(doc), source: '' }, 'read_only');
    return;
  }
  assert.equal(initial.assets.length, 0);
  await call('sbp_read', { asset: folder + '/Missing' }, 'not_script_blueprint');
  await call('sbp_create', { asset: other, parent: '/Script/Engine.NotARealClass' }, 'invalid_parent');
  const compile = async (doc, state = 'succeeded') => {
    let job = await call('sbp_compile', at(doc));
    const id = job.job_id;
    while (job.state === 'running' && Date.now() < deadline) {
      await sleep(150);
      job = await ro('sbp_job', { job_id: id });
      assert.equal(id, job.job_id);
    }
    assert.equal(job.state, state, job.diagnostics);
    return job;
  };
  if (withNative) {
    const files = await call('sbp_create', { asset: native, parent: '/Script/CoreUObject.Object' });
    assert.equal(files.format, 'native');
    assert.equal(files.type, 'U' + native.split('/').at(-1));
    assert.ok(files.source.includes('class ' + files.type + ' : public UObject'));
    assert.ok(files.parent_class.startsWith('/Script/') && files.class_path.endsWith('_C'));
    assert.ok(files.header_file.endsWith('.h') && files.implementation_file.endsWith('.cpp'));
    const edit = { source: files.source.replace('};', '    UFUNCTION(BlueprintCallable, Category="Test")\n    int32 Probe() const;\n};'),
      implementation: files.implementation + '\nint32 ' + files.type + '::Probe() const { return 43; }\n' };
    const staged = await call('sbp_write_draft', { ...at(files), ...edit });
    assert.ok(staged.has_draft && staged.disk_implementation === files.implementation);
    await call('sbp_compile', at(staged), 'publish_files_required');
    await call('sbp_write_draft', { ...at(files), ...edit }, 'stale_revision');
    const reset = await call('sbp_discard_draft', at(staged));
    assert.equal(reset.source, files.source);
    const draft = await call('sbp_write_draft', { ...at(reset), ...edit });
    const compiled = await call('sbp_compile', { ...at(draft), publish_files: true });
    assert.equal(compiled.state, 'succeeded', compiled.diagnostics);
    assert.ok(compiled.files_written && compiled.document.has_live_binding);
    assert.equal((await ro('sbp_job', { job_id: compiled.job_id })).state, 'succeeded');
    const result = await ro('sbp_read', { asset: native });
    assert.ok(result.source.includes('int32 Probe()') && result.implementation.includes('return 43;'));
    assert.ok(!(await call('sbp_save', at(result))).dirty);
    await call('sbp_create', { asset: derived, parent: files.parent_class, derive_native: true, legacy_inline: true }, 'invalid_parent');
    const subtype = await call('sbp_create', { asset: derived, parent: files.parent_class, derive_native: true });
    assert.equal(subtype.base_class, files.parent_class);
    assert.ok(subtype.source.includes(' : public ' + files.type) && subtype.header_file !== files.header_file);
    assert.ok(!(await call('sbp_save', at(subtype))).dirty);
  }
  let a = await call('sbp_create', { asset: actor, parent: '/Script/Engine.Actor', legacy_inline: true });
  assert.ok(a.source.includes('class AScript') && a.type.startsWith('ABP_Actor'));
  await call('sbp_create', { asset: actor, parent: '/Script/Engine.Actor' }, 'already_exists');
  a = await call('sbp_write_draft', { ...at(a), source: a.source.replace('UCLASS()', 'UCLASS(Blueprintable)') });
  a = (await compile(a)).document;
  assert.ok(!a.has_draft && a.has_live_binding);
  await call('sbp_save', at(a));
  let child = await call('sbp_create', { asset: folder + '/BP_Derived', parent: actor });
  assert.equal(child.parent_class, a.class_path);
  child = (await compile(child)).document;
  await call('sbp_save', at(child));
  let b = await call('sbp_create', { asset: other, parent: '/Script/CoreUObject.Object', legacy_inline: true });
  const before = b;
  const source = b.source.replace('};',
    '// 测试真实类引用\nUFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value)\n{\n    UClass* Target = ' +
    a.type + '::StaticClass();\n    return Target && Target != StaticClass() ? Value + 1 : -10;\n}\n};');
  b = await call('sbp_write_draft', { ...at(b), source, auto_include: true });
  assert.ok(b.has_draft && b.inserted_includes.includes(a.include) && b.source.includes('测试真实类引用'));
  assert.ok(!b.source.includes('EditorDocuments'));
  await call('sbp_write_draft', { ...at(before), source: '' }, 'stale_revision');
  await call('sbp_save', at(b), 'unpublished');
  b = (await compile(b)).document;
  const good = await ro('sbp_read', { asset: other });
  assert.ok(!good.has_draft && good.has_live_binding && good.revision === b.revision);
  assert.ok(good.accepted_api.members.some(m => m.name === 'Evaluate'));
  const racing = await call('sbp_write_draft', { ...at(good), source: good.source.replace('Value + 1', 'Value + 88') });
  await compile(racing, 'superseded');
  const local = await ro('sbp_read', { asset: other });
  assert.equal(local.accepted_revision, good.accepted_revision);
  assert.equal(local.source, good.source.replace('Value + 1', 'Value + 89'));
  const invalid = good.source.replace('Value + 1', 'MissingMCPFunction(Value)');
  const draft = await call('sbp_write_draft', { ...at(local), source: invalid });
  const failed = await compile(draft, 'failed');
  assert.ok(failed.diagnostics.includes('MissingMCPFunction'));
  const current = await ro('sbp_read', { asset: other });
  assert.equal(current.accepted_revision, good.accepted_revision);
  assert.equal(current.source, invalid);
  assert.equal(current.accepted_source, good.source);
  assert.ok(current.has_live_binding);
  await call('sbp_save', at(current), 'unpublished');
  writeFileSync(signal + '.failed', '');
  await waitFor('ClingMCPProbe old=41');
  const restored = await call('sbp_discard_draft', at(current));
  assert.equal(restored.source, good.source);
  const changed = await call('sbp_write_draft', { ...at(restored), source: restored.source.replace('Value + 1', 'Value + 2') });
  const updated = (await compile(changed)).document;
  assert.notEqual(updated.accepted_revision, good.accepted_revision);
  assert.ok(updated.class_path === good.class_path && updated.has_live_binding);
  const saved = await call('sbp_save', at(updated));
  assert.ok(!saved.dirty && !saved.has_draft);
  const assets = (await ro('sbp_list', { folder })).assets;
  assert.equal(assets.length, withNative ? 5 : 3);
  assert.ok(assets.includes(other) && assets.includes(actor));
}

mkdirSync(dirname(signal), { recursive: true });
try {
  await exercise();
  writeFileSync(signal + '.done', '');
  console.log(JSON.stringify({ mode, ok: true }));
} catch (error) {
  writeFileSync(signal + '.abort', '');
  throw error;
} finally {
  for (const p of clients) p.stdin.end();
}
