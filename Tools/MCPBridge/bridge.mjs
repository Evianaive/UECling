import { execFileSync } from 'node:child_process';
import { closeSync, fstatSync, openSync, readdirSync, readFileSync, readSync, realpathSync, statSync } from 'node:fs';
import { dirname, isAbsolute, join, relative, resolve, sep } from 'node:path';
import { createInterface } from 'node:readline';
import { fileURLToPath } from 'node:url';

// Live tools are project-scoped and work in an ordinary installed plugin.
// With no arguments, preserve the original read-only research diagnostics.
const options = process.argv.slice(2);
const live = options[0] === '--project' && options[1] &&
  (options.length === 2 || (options.length === 3 && options[2] === '--write'));
if (options.length && !live) throw new Error('Usage: node bridge.mjs [--project <absolute .uproject> [--write]]');
const root = live ? '' : findWorkspaceRoot(dirname(fileURLToPath(import.meta.url)));
const projectsRoot = join(root, 'projects');
const runsRoot = join(root, 'runs');
const artifactsRoot = join(root, 'artifacts');
const idPattern = /^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$/;
const instancePattern = /^\d+@\d+$/;
const versions = ['2025-11-25', '2025-06-18', '2025-03-26', '2024-11-05'];

function findWorkspaceRoot(start) {
  let directory = realpathSync(start);
  while (true) {
    if (['projects', 'runs', 'artifacts'].every(name =>
      statSync(join(directory, name), { throwIfNoEntry: false })?.isDirectory())) {
      return directory;
    }

    const parent = dirname(directory);
    if (parent === directory) {
      throw new Error(`Cannot find the research workspace containing ${start}`);
    }
    directory = parent;
  }
}

class DiagnosticError extends Error {
  constructor(code, message) {
    super(message);
    this.code = code;
  }
}

function isObject(value) {
  return value !== null && typeof value === 'object' && !Array.isArray(value);
}

function within(directory, path) {
  const child = relative(directory, path);
  return child !== '' && child !== '..' && !child.startsWith(`..${sep}`) && !isAbsolute(child);
}

function existingChild(directory, path) {
  const candidate = resolve(directory, path);
  if (!within(directory, candidate)) return null;
  try {
    const actual = realpathSync(candidate);
    return within(directory, actual) ? actual : null;
  } catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ENOTDIR') return null;
    throw error;
  }
}

function evidenceFile(directory, name) {
  const path = existingChild(directory, name);
  return path && statSync(path).isFile() ? path : null;
}

function readRecord(directory, name) {
  const path = evidenceFile(directory, name);
  if (!path) return null;
  try {
    const value = JSON.parse(readFileSync(path, 'utf8').replace(/^\uFEFF/, ''));
    if (isObject(value)) return value;
  } catch (error) {
    if (!(error instanceof SyntaxError)) throw error;
  }
  throw new DiagnosticError('unreadable_evidence', `Expected a JSON object in ${path}`);
}

function findProject(projectId) {
  const directory = existingChild(projectsRoot, projectId);
  const project = directory && readRecord(directory, 'case.json');
  const uproject = project?.project_id === projectId &&
    typeof project.uproject === 'string' && !isAbsolute(project.uproject) &&
    evidenceFile(directory, project.uproject);
  if (!uproject || !uproject.toLowerCase().endsWith('.uproject')) {
    throw new DiagnosticError('project_not_found', `No registered Unreal project matches ${projectId}`);
  }
  return {
    project_id: projectId,
    uproject,
    case_path: join(directory, 'case.json'),
    engine_changelist: project.engine_changelist ?? null,
    plugin_build_id: project.plugin_build_id ?? null,
    compiler_build_id: project.cppinterop_build_id ?? null,
  };
}

function listProjects() {
  const projects = [];
  const errors = [];
  for (const entry of readdirSync(projectsRoot, { withFileTypes: true })) {
    if (!entry.isDirectory() || !idPattern.test(entry.name)) continue;
    if (!evidenceFile(join(projectsRoot, entry.name), 'case.json')) continue;
    try {
      projects.push(findProject(entry.name));
    } catch (error) {
      if (!(error instanceof DiagnosticError)) throw error;
      errors.push({ project_id: entry.name, code: error.code, message: error.message });
    }
  }
  projects.sort((a, b) => a.project_id.localeCompare(b.project_id));
  return { projects, errors };
}

function editorData(manifest) {
  return {
    pid: manifest.editor?.pid ?? manifest.editor_instance?.pid ?? manifest.editor_pid ?? null,
    arguments: manifest.editor?.arguments ?? manifest.editor_instance?.arguments ?? manifest.editor_args ?? [],
    started_at: manifest.editor?.started_at ?? manifest.editor_instance?.started_at ??
      manifest.editor_instance?.start ?? manifest.editor_started_at ?? null,
  };
}

function sameProjectPath(candidate, project) {
  if (typeof candidate !== 'string' || !isAbsolute(candidate)) return false;
  if (relative(candidate, project.uproject) === '') return true;
  try {
    return relative(realpathSync(candidate), project.uproject) === '';
  } catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ENOTDIR') return false;
    throw error;
  }
}

function projectArguments(args) {
  return args.map(arg => typeof arg === 'string' ? arg.replace(/^-project=/i, '').replace(/^"|"$/g, '') : '')
    .filter(arg => !arg.startsWith('-') && arg.toLowerCase().endsWith('.uproject'));
}

function findRun(project, runId) {
  const directory = existingChild(runsRoot, runId);
  const manifest = directory && readRecord(directory, 'manifest.json');
  if (manifest?.run_id !== runId) {
    throw new DiagnosticError('run_not_found', `No run manifest matches ${runId}`);
  }
  const inputCase = readRecord(directory, 'input/case.json');
  const editor = editorData(manifest);
  const projectIds = [manifest.project_id, manifest.project?.project_id, inputCase?.project_id].filter(Boolean);
  const projectPaths = [
    manifest.project,
    ...projectArguments(Array.isArray(editor.arguments) ? editor.arguments : []),
  ].filter(value => typeof value === 'string' && isAbsolute(value) && value.toLowerCase().endsWith('.uproject'));
  if (projectIds.some(id => id !== project.project_id) || projectPaths.some(path => !sameProjectPath(path, project)) ||
    (!projectIds.length && !projectPaths.length)) {
    throw new DiagnosticError('run_project_mismatch', `Run ${runId} does not identify project ${project.project_id}`);
  }
  const result = readRecord(directory, 'result.json');
  const execution = readRecord(directory, 'execution.json');
  if (result?.run_id && result.run_id !== runId) {
    throw new DiagnosticError('unreadable_evidence', `Run ID disagrees with result.json in ${runId}`);
  }
  return { directory, manifest, result, execution, editor };
}

function buildIds({ manifest, result }) {
  return [...new Set([
    ...(Array.isArray(manifest.build_ids) ? manifest.build_ids : []),
    manifest.build_id, manifest.plugin_build_id, manifest.compiler_build_id, manifest.cppinterop_build_id,
    manifest.worker_build_id, manifest.pch_build_id, manifest.project?.plugin_build_id,
    manifest.project?.cppinterop_build_id, result?.build_id, result?.plugin_build_id,
    result?.compiler_build_id, result?.cppinterop_build_id, result?.worker_build_id, result?.pch_build_id,
  ].filter(value => typeof value === 'string' && idPattern.test(value)))];
}

function editorExit({ result, execution, editor }) {
  return result?.editor_exit_code ?? (editor.pid ? execution?.exit_code : null) ?? null;
}

function matchingLiveRun(project, pid, startedAt, args) {
  const value = args.find(arg => arg.toLowerCase().startsWith('-abslog='))?.slice('-abslog='.length);
  if (!value || !isAbsolute(value) || !within(runsRoot, value)) return null;
  const [runId, name, extra] = relative(runsRoot, value).split(sep);
  if (name?.toLowerCase() !== 'editor.log' || extra || !idPattern.test(runId)) return null;
  try {
    const run = findRun(project, runId);
    const recordedStart = Date.parse(run.editor.started_at);
    // CIM and Get-Process can report the Windows creation time with different precision.
    if (run.editor.pid === pid && Math.abs(recordedStart - startedAt) <= 1 && editorExit(run) === null) {
      return { run_id: runId, build_ids: buildIds(run) };
    }
    return null;
  } catch (error) {
    if (error instanceof DiagnosticError) return null;
    throw error;
  }
}

function getEditors({ project_id, instance_id }) {
  const project = findProject(project_id);
  // Keep the Windows query constant so tool inputs cannot become PowerShell arguments.
  const script = `
    $ErrorActionPreference = 'Stop'
    [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
    $items = @(Get-CimInstance Win32_Process -Filter "Name='UnrealEditor.exe' OR Name='UnrealEditor-Cmd.exe'" |
      ForEach-Object { @{ pid = $_.ProcessId; started_at = $_.CreationDate.ToUniversalTime().ToString('o');
        exe = $_.ExecutablePath; command_line = $_.CommandLine } })
    ConvertTo-Json -InputObject $items -Depth 3 -Compress
  `;
  let processes;
  try {
    const shell = join(process.env.SystemRoot ?? 'C:\\Windows', 'System32/WindowsPowerShell/v1.0/powershell.exe');
    const encoded = Buffer.from(script, 'utf16le').toString('base64');
    const output = execFileSync(shell, ['-NoProfile', '-NonInteractive', '-EncodedCommand', encoded],
      { encoding: 'utf8', timeout: 5000, windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] });
    processes = JSON.parse(output);
  } catch {
    return { project_id, status: 'unknown', instances: [], reason: 'Windows Editor process query unavailable' };
  }
  const instances = [];
  let unassociated = 0;
  for (const process of processes) {
    // A Windows filename cannot contain a quote. Retain quoted portions of arguments with spaces.
    const args = process.command_line?.match(/(?:"[^"]*"|[^\s"])+/g)?.slice(1).map(arg => arg.replaceAll('"', '')) ?? [];
    const paths = projectArguments(args);
    const stamp = Date.parse(process.started_at);
    const id = Number.isFinite(stamp) ? `${process.pid}@${stamp}` : null;
    if (instance_id && id && id !== instance_id) continue;
    if (paths.length !== 1 || !isAbsolute(paths[0]) || !id) {
      unassociated++;
      continue;
    }
    if (!sameProjectPath(paths[0], project)) {
      if (instance_id) {
        throw new DiagnosticError('instance_project_mismatch', `Editor instance ${instance_id} belongs to another project`);
      }
      continue;
    }
    const run = matchingLiveRun(project, process.pid, stamp, args);
    instances.push({
      instance_id: id,
      pid: process.pid,
      started_at: process.started_at,
      exe: process.exe,
      uproject: project.uproject,
      run_id: run?.run_id ?? null,
      build_ids: run?.build_ids ?? [],
    });
  }
  const status = unassociated ? 'partial' : instances.length ? 'open' : 'closed';
  return { project_id, status, instances, unassociated_editors: unassociated };
}

function debugging(directory) {
  const path = existingChild(directory, 'debug');
  const names = path && statSync(path).isDirectory() ? readdirSync(path) : [];
  const pdbFiles = names.filter(name => name.toLowerCase().endsWith('.pdb'))
    .map(name => evidenceFile(path, name)).filter(Boolean);
  const identityFiles = names.filter(name => name.endsWith('-pdb-identity.json'))
    .map(name => evidenceFile(path, name)).filter(Boolean);
  return {
    pdb_file: pdbFiles.length ? 'present' : 'unobserved',
    pdb_files: pdbFiles,
    identity_evidence: identityFiles,
    debugger_symbol_load: 'unobserved',
    breakpoint: 'unobserved',
  };
}

function getRun({ project_id, run_id }) {
  const run = findRun(findProject(project_id), run_id);
  const { directory, manifest, result, execution, editor } = run;
  const jobs = Array.isArray(result?.worker_jobs) ? result.worker_jobs : [];
  return {
    project_id, run_id,
    phase: manifest.mode ?? result?.stage ?? null,
    status: result?.status ?? (result || execution ? 'result_recorded' : 'manifest_recorded'),
    editor_pid: editor.pid,
    recorded_editor_start: editor.started_at,
    editor_exit_code: editorExit(run),
    timed_out: execution?.timed_out ?? result?.timed_out ?? null,
    build_ids: buildIds(run),
    job_ids: jobs.map(job => job.job_id ?? job.stage).filter(Boolean),
    compile: result?.compile ?? null,
    isolation_passed: result?.isolation_passed ?? null,
    active_generation_preserved: result?.active_generation_preserved ?? null,
    active_pch_preserved: result?.active_pch_preserved ?? null,
    editor_log: evidenceFile(directory, 'editor.log'),
    compiler_log: evidenceFile(directory, 'stderr.log') ?? evidenceFile(directory, 'build.log'),
    evidence: ['manifest.json', 'result.json', 'execution.json', 'loaded-modules.json']
      .map(name => evidenceFile(directory, name)).filter(Boolean),
    debugging: debugging(directory),
  };
}

function errorLines(path) {
  const fd = openSync(path, 'r');
  try {
    const size = fstatSync(fd).size;
    const buffer = Buffer.alloc(Math.min(size, 64 * 1024));
    const count = readSync(fd, buffer, 0, buffer.length, Math.max(0, size - buffer.length));
    return buffer.toString('utf8', 0, count).split(/\r?\n/)
      .filter(line => /\b(?:fatal error|error(?=:)|failed|exception|timed out)\b/i.test(line))
      .slice(-12).map(line => line.trim().slice(0, 500));
  } finally {
    closeSync(fd);
  }
}

function getJob({ project_id, run_id, job_id }) {
  const run = findRun(findProject(project_id), run_id);
  const jobs = Array.isArray(run.result?.worker_jobs) ? run.result.worker_jobs : [];
  const matches = jobs.filter(job => (job.job_id ?? job.stage) === job_id);
  if (matches.length !== 1) {
    throw new DiagnosticError(matches.length ? 'job_ambiguous' : 'job_not_found',
      `Expected one job ${job_id} in run ${run_id}, found ${matches.length}`);
  }
  const job = matches[0];
  const log = idPattern.test(job.stage ?? '') ?
    evidenceFile(run.directory, join('worker-jobs', job.stage, 'worker.log')) : null;
  return {
    project_id, run_id, job_id,
    stage: job.stage ?? null,
    operation: job.operation ?? null,
    editor_pid: job.editor_pid ?? run.editor.pid,
    worker_pid: job.worker_pid ?? null,
    exit_code: job.exit_code ?? null,
    exit_hex: job.exit_hex ?? null,
    timed_out: job.timed_out ?? null,
    elapsed_ms: job.elapsed_ms ?? null,
    expected_status_matched: job.expected_status_matched ?? null,
    operation_evidence_observed: job.operation_evidence_observed ?? null,
    worker_build_id: run.result.worker_build_id ?? run.manifest.worker_build_id ?? null,
    compiler_build_id: run.result.compiler_build_id ?? run.manifest.cppinterop_build_id ?? null,
    compiler_dll: job.compiler_dll ?? null,
    compiler_sha256: job.compiler_sha256 ?? null,
    worker_log: log,
    diagnostics: log && (job.timed_out || job.exit_code !== 0) ? errorLines(log) : [],
  };
}

function getBuild({ project_id, run_id, build_id }) {
  const run = findRun(findProject(project_id), run_id);
  if (!buildIds(run).includes(build_id)) {
    throw new DiagnosticError('build_run_mismatch', `Run ${run_id} does not reference build ${build_id}`);
  }
  const directory = existingChild(artifactsRoot, build_id);
  const manifest = directory && readRecord(directory, 'manifest.json');
  if (manifest?.build_id !== build_id) {
    throw new DiagnosticError('build_not_found', `No artifact manifest matches ${build_id}`);
  }
  const entries = manifest.artifacts ?? manifest.files;
  const pdbFiles = (Array.isArray(entries) ? entries : []).map(file => file.path ?? file.name)
    .filter(path => typeof path === 'string' && path.toLowerCase().endsWith('.pdb'))
    .map(path => evidenceFile(directory, path)).filter(Boolean);
  return {
    project_id, run_id, build_id,
    artifact_manifest: join(directory, 'manifest.json'),
    manifest,
    debugging: {
      pdb_file: pdbFiles.length ? 'present' : 'unobserved',
      pdb_files: pdbFiles,
      matching_guid_age: 'unobserved',
      debugger_symbol_load: 'unobserved',
      breakpoint: 'unobserved',
    },
  };
}

const idField = { type: 'string', pattern: idPattern.source };
const projectFields = { project_id: idField };
const runFields = { ...projectFields, run_id: idField };
const tools = live ? (await import('./script-blueprints.mjs')).scriptBlueprintTools(
  options[1], options[2] === '--write', DiagnosticError) : [
  ['list_projects', 'List registered UE test projects and current case metadata.', {}, [], listProjects],
  ['list_editor_instances', 'Observe Editor processes for the exact project, optionally filtering by instance ID.',
    { ...projectFields, instance_id: { type: 'string', pattern: instancePattern.source } }, ['project_id'], getEditors],
  ['get_run', 'Read an explicitly associated project run, builds, job IDs, logs and debug evidence paths.',
    runFields, ['project_id', 'run_id'], getRun],
  ['get_job', 'Read an explicitly associated Worker job, compiler status and bounded diagnostic lines.',
    { ...runFields, job_id: idField }, ['project_id', 'run_id', 'job_id'], getJob],
  ['get_build', 'Read an artifact manifest for a build referenced by the specified project run.',
    { ...runFields, build_id: idField }, ['project_id', 'run_id', 'build_id'], getBuild],
].map(([name, description, properties, required, handler]) => ({
  handler,
  definition: {
    name, description,
    inputSchema: { type: 'object', properties, required, additionalProperties: false },
    annotations: { readOnlyHint: true, openWorldHint: false },
  },
}));

let protocolVersion;
let initialized = false;

function send(payload) {
  process.stdout.write(`${JSON.stringify({ jsonrpc: '2.0', ...payload })}\n`);
}

function rpcError(id, code, message) {
  send({ id, error: { code, message } });
}

function toolResult(id, value, isError = false) {
  const result = { content: [{ type: 'text', text: JSON.stringify(value) }], isError };
  if (versions.indexOf(protocolVersion) <= 1) result.structuredContent = value;
  send({ id, result });
}

async function callTool(id, params) {
  const tool = tools.find(tool => tool.definition.name === params?.name);
  const args = params?.arguments ?? {};
  if (!tool) return rpcError(id, -32602, 'Unknown tool');
  const { properties, required } = tool.definition.inputSchema;
  if (!isObject(args) || required.some(key => !Object.hasOwn(args, key)) ||
    Object.entries(args).some(([key, value]) => !Object.hasOwn(properties, key) ||
      typeof value !== properties[key].type ||
      (typeof value === 'string' && (value.includes('\0') || value.length > (properties[key].maxLength ?? 4096) ||
        (properties[key].pattern && !new RegExp(properties[key].pattern).test(value)))))) {
    return rpcError(id, -32602, 'Invalid tool arguments');
  }
  try {
    const result = await tool.handler(args);
    toolResult(id, result, live && Boolean(result.code));
  } catch (error) {
    if (error instanceof DiagnosticError) {
      toolResult(id, { code: error.code, message: error.message }, true);
    } else {
      console.error(error.message);
      toolResult(id, live ? { code: 'bridge_error', message: 'Unable to contact the selected Script Blueprint editor.' }
        : { code: 'evidence_unavailable', message: 'Unable to read the requested local evidence' }, true);
    }
  }
}

function onLine(line) {
  let request;
  try {
    request = JSON.parse(line);
  } catch {
    return rpcError(null, -32700, 'Parse error');
  }
  if (!isObject(request) || request.jsonrpc !== '2.0' || typeof request.method !== 'string') {
    return rpcError(null, -32600, 'Invalid request');
  }
  const { id, method, params } = request;
  if (!Object.hasOwn(request, 'id')) {
    if (method === 'notifications/initialized' && protocolVersion) initialized = true;
    return;
  }
  if (typeof id !== 'string' && !Number.isInteger(id)) return rpcError(null, -32600, 'Invalid request ID');
  if (method === 'ping') return send({ id, result: {} });
  if (method === 'initialize') {
    if (protocolVersion || typeof params?.protocolVersion !== 'string') {
      return rpcError(id, -32602, 'Expected a single initialize request with protocolVersion');
    }
    protocolVersion = versions.includes(params.protocolVersion) ? params.protocolVersion : versions[0];
    return send({
      id,
      result: { protocolVersion, capabilities: { tools: { listChanged: false } },
        serverInfo: live ? { name: 'uecling-script-blueprints', version: '1.0.0' }
          : { name: 'uecling-diagnostics', version: '0.1.0' } },
    });
  }
  if (!initialized) return rpcError(id, -32002, 'Server not initialized');
  if (method === 'tools/list') return send({ id, result: { tools: tools.map(tool => tool.definition) } });
  if (method === 'tools/call') return callTool(id, params);
  return rpcError(id, -32601, 'Method not found');
}

createInterface({ input: process.stdin, crlfDelay: Infinity, terminal: false }).on('line', onLine);
