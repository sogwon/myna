'use strict';
// Runs Mynah scripts from Node.js. Each script runs as its own `mynah` process.
//   run(script, options)    -> Promise of { stdout, stderr, lines, json() }
//   stream(script, options) -> async iterable of output lines, as they are printed

const { spawn } = require('node:child_process');
const os = require('node:os');
const readline = require('node:readline');

const WINDOWS = process.platform === 'win32';
const STOP_GRACE_MS = 2000;     // after asking to end, force it this much later
const running = new Set();      // child processes still running, stopped when Node exits

const EXIT_KINDS = { 64: 'usage', 65: 'compile', 70: 'runtime', 74: 'file' };

class MynahError extends Error {
  constructor(message, details) {
    super(message);
    this.name = 'MynahError';
    Object.assign(this, details);
  }
}

// Starts `mynah`. Agents that the script starts are in the same process group (POSIX) or process tree (Windows),
// so stopping it stops them too. `done` never rejects: it resolves with how the process ended.
function launch(script, options = {}) {
  const { input, args = [], cwd, env, log, bin, timeout, signal } = options;
  // a script path that starts with '-' gets './' in front, so mynah does not read it as an option
  // (this works with every mynah version, unlike '--')
  const path = String(script).startsWith('-') ? `./${script}` : String(script);
  const argv = ['--log', typeof log === 'string' ? log : os.devNull, path, ...args.map(String)];
  const child = spawn(bin || process.env.MYNAH_BIN || 'mynah', argv, {
    cwd,
    env,
    stdio: [input === undefined ? 'ignore' : 'pipe', 'pipe', 'pipe'],
    detached: !WINDOWS,           // its own process group, so the agents can be stopped with it
    windowsHide: true,
  });
  running.add(child);

  let reason = null;              // 'timeout' or 'aborted' when we stopped it
  const stop = (why) => {
    if (!reason) reason = why;
    stopTree(child);
  };

  const stderr = [];
  child.stderr.on('data', (chunk) => stderr.push(chunk));

  if (input !== undefined) {
    child.stdin.on('error', () => {});      // the script may end without reading its input
    child.stdin.end(typeof input === 'string' || Buffer.isBuffer(input) ? input : JSON.stringify(input) + '\n');
  }

  let timer = null;
  if (timeout > 0) timer = setTimeout(() => stop('timeout'), timeout);
  const onAbort = () => stop('aborted');
  if (signal) {
    if (signal.aborted) onAbort();
    else signal.addEventListener('abort', onAbort, { once: true });
  }

  const done = new Promise((resolve) => {
    let spawnError = null;
    child.once('error', (err) => { spawnError = err; });
    child.once('close', (code, sig) => {
      running.delete(child);
      clearTimeout(timer);
      if (signal) signal.removeEventListener('abort', onAbort);
      resolve({ code, signal: sig, spawnError, stderr: Buffer.concat(stderr).toString('utf8') });
    });
  });

  return { child, done, stop, reason: () => reason };
}

// Asks the process and its agents to end, and forces them after STOP_GRACE_MS
function stopTree(child) {
  if (child.pid === undefined) return;
  if (WINDOWS) {
    if (child.exitCode === null && child.signalCode === null) {
      spawn('taskkill', ['/pid', String(child.pid), '/T', '/F'], { stdio: 'ignore', windowsHide: true }).on('error', () => {});
    }
    return;
  }
  // The group is signalled even after `mynah` itself has ended: an agent may still be running in it
  const kill = (sig) => { try { process.kill(-child.pid, sig); } catch { /* the group is gone */ } };
  kill('SIGTERM');
  setTimeout(() => kill('SIGKILL'), STOP_GRACE_MS).unref();
}

// Turns how the process ended into an error, or null when it succeeded
function failure(script, launched, end, stdout) {
  const why = launched.reason();
  const details = { script: String(script), exitCode: end.code, signal: end.signal, stdout, stderr: end.stderr };
  if (end.spawnError) {
    return new MynahError(`cannot run mynah: ${end.spawnError.message}`, { ...details, kind: 'spawn', cause: end.spawnError });
  }
  if (why === 'timeout') return new MynahError(`mynah script timed out: ${script}`, { ...details, kind: 'timeout' });
  if (why === 'aborted') return new MynahError(`mynah script was aborted: ${script}`, { ...details, kind: 'aborted' });
  if (end.code === 0) return null;
  const message = end.stderr.trim() || `mynah exited with ${end.code === null ? `signal ${end.signal}` : `code ${end.code}`}`;
  return new MynahError(message, { ...details, kind: EXIT_KINDS[end.code] || 'exit' });
}

function splitLines(text) {
  const lines = text.split(/\r?\n/);
  if (lines[lines.length - 1] === '') lines.pop();
  return lines;
}

// Runs the script to the end. Resolves with its output, or rejects with a MynahError
async function run(script, options) {
  const launched = launch(script, options);
  const out = [];
  launched.child.stdout.on('data', (chunk) => out.push(chunk));
  const end = await launched.done;
  const stdout = Buffer.concat(out).toString('utf8');
  const error = failure(script, launched, end, stdout);
  if (error) throw error;
  const lines = splitLines(stdout);
  return {
    stdout,
    stderr: end.stderr,
    lines,
    // the last line that is not empty, read as JSON: the usual way for a script to return a value
    json() {
      for (let i = lines.length - 1; i >= 0; i--) if (lines[i].trim() !== '') return JSON.parse(lines[i]);
      throw new MynahError(`mynah script printed nothing: ${script}`, { kind: 'output', stdout, stderr: end.stderr });
    },
  };
}

// Yields each line the script prints, as soon as mynah writes it out. Throws a MynahError at the end if the script failed.
// Leaving the loop early (break, return, an exception) stops the script and its agents.
async function* stream(script, options) {
  const launched = launch(script, options);
  const lines = readline.createInterface({ input: launched.child.stdout, crlfDelay: Infinity });
  let finished = false;
  try {
    for await (const line of lines) yield line;
    const end = await launched.done;
    finished = true;
    const error = failure(script, launched, end, '');
    if (error) throw error;
  } finally {
    lines.close();
    if (!finished) launched.stop('aborted');
  }
}

process.on('exit', () => { for (const child of running) stopTree(child); });

module.exports = { run, stream, MynahError };
