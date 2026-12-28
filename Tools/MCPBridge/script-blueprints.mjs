// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
import { randomUUID } from 'node:crypto';
import { lstatSync, readFileSync, readdirSync, realpathSync } from 'node:fs';
import { readFile, rename, unlink, writeFile } from 'node:fs/promises';
import { isAbsolute, join } from 'node:path';
import { setTimeout as pause } from 'node:timers/promises';

const guid = '^[A-F0-9]{32}$';
const instance = { type: 'string', pattern: guid, description: 'Exact instance_id returned by sbp_instances.' };
const asset = { type: 'string', pattern: '^/Game/[^.:\\\\\\n\\r]+$', maxLength: 500,
  description: 'Canonical package name, e.g. /Game/Combat/BP_Weapon. No .uasset or _C suffix.' };
const version = { type: 'string', pattern: '^[A-Fa-f0-9]{64}$',
  description: 'Current revision from sbp_read or the last edit. Re-read on conflict.' };
const session = { instance_id: instance };
const target = { ...session, asset };
const edit = { ...target, expected_revision: version };

export function scriptBlueprintTools(projectFile, allowWrites, BridgeError) {
  if (!isAbsolute(projectFile) || !projectFile.toLowerCase().endsWith('.uproject') ||
      !lstatSync(projectFile).isFile()) throw new Error('--project must name an existing absolute .uproject');
  const project = realpathSync.native(projectFile);
  const base = join(process.env.LOCALAPPDATA, 'UECling', 'ScriptBlueprintMCP');

  function instances() {
    const found = [];
    if (!lstatSync(base, { throwIfNoEntry: false })?.isDirectory()) return found;
    for (const entry of readdirSync(base, { withFileTypes: true })) {
      if (!entry.isFile() || !entry.name.endsWith('.session')) continue;
      const id = entry.name.slice(0, -8);
      if (!new RegExp(guid).test(id)) continue;
      try {
        const path = join(base, entry.name);
        const stat = lstatSync(path);
        if (!stat.isFile() || stat.size > 16384) continue;
        const row = JSON.parse(readFileSync(path, 'utf8'));
        if (row.instance_id !== id || !Number.isSafeInteger(row.pid) || row.pid <= 0 ||
            !isAbsolute(row.project) || realpathSync.native(row.project).toLowerCase() !== project.toLowerCase()) continue;
        process.kill(row.pid, 0); // Existence check only. A closed editor cannot take a job.
        found.push({ instance_id: id, project, pid: row.pid, engine: row.engine,
          timeline_session: row.timeline_session, writable: allowWrites && row.writable === true });
      } catch {
        // A stopped or partially initialized session is not a target.
      }
    }
    return found;
  }

  async function request(tool, args, write) {
    const { instance_id, ...parameters } = args;
    const editor = instances().find(row => row.instance_id === instance_id);
    if (!editor) throw new BridgeError('editor_unavailable', 'Run sbp_instances and select an enabled editor for this project.');
    if (write && !editor.writable) throw new BridgeError('read_only', 'Enable UECling.MCP write in this editor and --write on this bridge.');
    const id = randomUUID().replaceAll('-', '').toUpperCase();
    const stem = join(base, editor.instance_id + '.' + id);
    const pending = stem + '.request';
    const staged = stem + '.tmp';
    const completed = stem + '.response';
    // First-time native class creation can build the project's PCMs. Keep
    // the editor request id valid until its bounded factory wait has ended.
    const nativeBuild = (tool === 'sbp_create' && !args.legacy_inline) || tool === 'sbp_compile';
    const deadline = Date.now() + (nativeBuild ? 615000 : 30000);
    const body = JSON.stringify({ id, instance_id, tool, arguments: parameters, deadline: Math.floor(deadline / 1000) });
    try {
      await writeFile(staged, body, { flag: 'wx', encoding: 'utf8' });
      await rename(staged, pending);
      while (Date.now() <= deadline + 3000) {
        try {
          const raw = await readFile(completed, 'utf8');
          const reply = JSON.parse(raw);
          if (reply.request_id !== id || reply.instance_id !== instance_id)
            throw new BridgeError('mismatched_response', 'Mismatched editor response.');
          return reply;
        } catch (error) {
          if (!['ENOENT', 'EBUSY'].includes(error.code)) throw error;
        }
        await pause(65);
      }
      throw new BridgeError('editor_timeout', 'Read the current state before retrying. An accepted edit may already have run.');
    } finally {
      await Promise.allSettled([staged, pending, completed].map(path => unlink(path)));
    }
  }

  function tool(name, description, properties, { write = false, optional = [], handler } = {}) {
    return {
      handler: handler ?? (args => request(name, args, write)),
      definition: {
        name, description,
        inputSchema: { type: 'object', properties, additionalProperties: false,
          required: Object.keys(properties).filter(key => !optional.includes(key)) },
        annotations: { readOnlyHint: !write, destructiveHint: write && name !== 'sbp_create', openWorldHint: false },
      },
    };
  }

  const tools = [
    tool('sbp_instances', 'List enabled Script Blueprint editors for this project. Never pick an editor implicitly.', {},
      { handler: () => ({ project, instances: instances() }) }),
    tool('sbp_list', 'List native and inline Script Blueprint packages from the Asset Registry. No project-wide asset loads.',
      { ...session, folder: { type: 'string', pattern: '^/Game(?:/[^.:\\\\\\n\\r]+)?$', maxLength: 500 },
        after: { ...asset, description: 'next_after from the previous page.' } }, { optional: ['folder', 'after'] }),
    tool('sbp_read', 'Read one Script Blueprint. Native returns the real C++ header in source, implementation, file paths, class, parent and revision. Inline returns its embedded source and accepted API.', target),
    tool('sbp_job', 'Poll a compile by its Compile Timeline job_id. Check state for succeeded, failed or superseded.',
      { ...session, job_id: { type: 'string', pattern: guid } }),
  ];
  if (allowWrites) tools.push(
    tool('sbp_create', 'Create an unsaved Script Blueprint. A new native base writes and builds .h/.cpp files. An existing script class reuses its files. An inline parent requires its legacy format.',
      { ...target, parent: { type: 'string', maxLength: 500, description: 'Loaded native class such as /Script/Engine.Actor or an inline parent package under /Game.' },
        derive_native: { type: 'boolean', description: 'Use an existing managed native parent_class to create a new C++ subclass with its own files. Asset defaults are not inherited.' },
        legacy_inline: { type: 'boolean', description: 'Explicitly create an embedded document for compatibility.' } },
      { write: true, optional: ['legacy_inline', 'derive_native'] }),
    tool('sbp_write_draft', 'Stage a full header and optional implementation for a native asset in this session. Inline assets take one document and support auto_include. Does not write files.',
      { ...edit, source: { type: 'string', maxLength: 524288 }, implementation: { type: 'string', maxLength: 524288 }, auto_include: { type: 'boolean' } },
      { write: true, optional: ['auto_include', 'implementation'] }),
    tool('sbp_compile', 'Compile trusted C++ in the target editor. Native drafts require publish_files=true, writing shared script files even on compile failure. Does not save the asset. Poll sbp_job if running.',
      { ...edit, publish_files: { type: 'boolean' } }, { write: true, optional: ['publish_files'] }),
    tool('sbp_discard_draft', 'Discard the current draft, restoring the file or accepted inline source. Does not save.', edit, { write: true }),
    tool('sbp_save', 'Save only this compiled asset package, including other pending changes in that package. Reject unpublished drafts.',
      edit, { write: true }),
  );
  return tools;
}
