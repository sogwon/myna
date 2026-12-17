export interface RunOptions {
  /** Written to the script's standard input. A string or Buffer as is; any other value as one line of JSON (read it with `from_json(input())`) */
  input?: unknown;
  /** The script's arguments: `args()` */
  args?: Array<string | number>;
  /** Working directory. The script path and the agents' relative paths are read from here */
  cwd?: string;
  env?: NodeJS.ProcessEnv;
  /** Path of the log file. By default nothing is logged */
  log?: string;
  /** The mynah program. Default: the MYNAH_BIN environment variable, then `mynah` on the PATH */
  bin?: string;
  /** Milliseconds before the script and its agents are stopped */
  timeout?: number;
  /** Stops the script and its agents when aborted */
  signal?: AbortSignal;
}

export interface RunResult {
  stdout: string;
  stderr: string;
  /** stdout split into lines */
  lines: string[];
  /** The last line that is not empty, parsed as JSON */
  json<T = unknown>(): T;
}

export type MynahErrorKind = 'compile' | 'runtime' | 'file' | 'usage' | 'exit' | 'spawn' | 'timeout' | 'aborted' | 'output';

export class MynahError extends Error {
  name: 'MynahError';
  kind: MynahErrorKind;
  script: string;
  exitCode: number | null;
  signal: NodeJS.Signals | null;
  stdout: string;
  stderr: string;
}

/** Runs the script to the end */
export function run(script: string, options?: RunOptions): Promise<RunResult>;

/** Yields each line as mynah writes it out. Leaving the loop early stops the script and its agents */
export function stream(script: string, options?: RunOptions): AsyncGenerator<string, void, undefined>;
