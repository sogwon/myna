'use strict';
// Uses the mynah program built at the repository root, or the one MYNAH_BIN names
const test = require('node:test');
const assert = require('node:assert');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { run, stream, MynahError } = require('..');

const fixtures = path.join(__dirname, '..', '..', 'test', 'embed');
const bin = process.env.MYNAH_BIN || path.join(__dirname, '..', '..', process.platform === 'win32' ? 'mynah.exe' : 'mynah');
const opts = (more) => ({ bin, cwd: fixtures, ...more });

function alive(pid) {
  try { process.kill(pid, 0); return true; } catch { return false; }
}

async function waitFor(check, ms) {
  for (const end = Date.now() + ms; Date.now() < end; await new Promise((r) => setTimeout(r, 50))) if (check()) return true;
  return check();
}

// Runs hang.myn and returns the process id of the agent it started
function hangPidFile() {
  return path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'mynah-node-')), 'pid');
}
async function agentStopped(pidFile) {
  assert.ok(await waitFor(() => fs.existsSync(pidFile) && fs.readFileSync(pidFile, 'utf8') !== '', 5000), 'the agent did not start');
  const pid = Number(fs.readFileSync(pidFile, 'utf8'));
  assert.ok(await waitFor(() => !alive(pid), 5000), `the agent ${pid} is still running`);
}

test('run passes args and JSON input, and reads the JSON result', async () => {
  const r = await run('echo.myn', opts({ args: ['a', 3], input: { text: 'hi', n: [1, 2] } }));
  assert.deepStrictEqual(r.lines[0], 'before');
  assert.deepStrictEqual(r.json(), { args: ['a', '3'], req: { text: 'hi', n: [1, 2] } });
});

test('without input, input() reads the end of input', async () => {
  const r = await run('echo.myn', opts());
  assert.deepStrictEqual(r.json(), { args: [], req: null });
});

test('a runtime error rejects with the message and the output so far', async () => {
  await assert.rejects(run('runtime_error.myn', opts()), (e) => {
    assert.ok(e instanceof MynahError);
    assert.strictEqual(e.kind, 'runtime');
    assert.strictEqual(e.exitCode, 70);
    assert.match(e.message, /Runtime error: cannot assign past the end of a list/);
    assert.strictEqual(e.stdout.trim(), 'partial');
    return true;
  });
});

test('a compile error rejects with kind compile', async () => {
  await assert.rejects(run('compile_error.myn', opts()), { name: 'MynahError', kind: 'compile', exitCode: 65 });
});

test('a script whose name starts with - is not read as an option', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'mynah-node-'));
  fs.writeFileSync(path.join(dir, '-d'), 'print("dash")\n');
  const r = await run('-d', { bin, cwd: dir });
  assert.deepStrictEqual(r.lines, ['dash']);
});

test('a missing script and a missing program are errors', async () => {
  await assert.rejects(run('no-such-script.myn', opts()), { kind: 'file', exitCode: 74 });
  await assert.rejects(run('echo.myn', opts({ bin: 'no-such-mynah-program' })), { kind: 'spawn' });
});

test('stream yields a line before the script ends', async () => {
  const start = Date.now();
  const seen = [];
  for await (const line of stream('slow.myn', opts())) seen.push([line, Date.now() - start]);
  assert.deepStrictEqual(seen.map((s) => s[0]), ['first', 'second']);
  assert.ok(seen[0][1] < 700, `the first line arrived after ${seen[0][1]} ms`);
  assert.ok(seen[1][1] >= 900, `the second line arrived after ${seen[1][1]} ms`);
});

test('stream throws at the end when the script fails', async () => {
  const seen = [];
  await assert.rejects(async () => { for await (const line of stream('runtime_error.myn', opts())) seen.push(line); },
    { kind: 'runtime' });
  assert.deepStrictEqual(seen, ['partial']);
});

test('a timeout stops the script and its agent', async () => {
  const pidFile = hangPidFile();
  await assert.rejects(run('hang.myn', opts({ args: [pidFile], timeout: 1000 })), { kind: 'timeout' });
  await agentStopped(pidFile);
});

test('an abort signal stops the script', async () => {
  const pidFile = hangPidFile();
  const ac = new AbortController();
  setTimeout(() => ac.abort(), 1000);
  await assert.rejects(run('hang.myn', opts({ args: [pidFile], signal: ac.signal })), { kind: 'aborted' });
  await agentStopped(pidFile);
});

test('leaving a stream early stops the script and its agent', async () => {
  const pidFile = hangPidFile();
  for await (const line of stream('hang.myn', opts({ args: [pidFile] }))) {
    assert.strictEqual(line, 'started');
    await waitFor(() => fs.existsSync(pidFile) && fs.readFileSync(pidFile, 'utf8') !== '', 5000);
    break;
  }
  await agentStopped(pidFile);
});
