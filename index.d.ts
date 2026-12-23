declare module '@port-labs/jq-node-bindings' {
  type ExecOptions = { enableEnv?: boolean, throwOnError?: boolean };
  type ExecAsyncOptions = { enableEnv?: boolean, throwOnError?: boolean, timeoutSec?: number };

  export class JqExecError extends Error {
  }

  export class JqExecCompileError extends Error {
  }

  export function exec(json: object, input: string, options?: ExecOptions): object | Array<any> | string | number | boolean | null;
  export function execAsync(json: object, input: string, options?: ExecAsyncOptions): Promise<object | Array<any> | string | number | boolean | null>;
  /** Sets the cache budget, counted in compiled programs (a filter can hold several). */
  export function setCacheSize(cacheSize: number): void;
  export type JqStats = {
    hits: number; compiles: number; compileErrors: number; errorHits: number; evictions: number;
    programs: number; idlePrograms: number; filters: number; budget: number;
  };
  export function getStats(): JqStats;
  export function renderRecursively(json: object, input: object | Array<any> | string | number | boolean | null, execOptions?: ExecOptions): object | Array<any> | string | number | boolean | null;
  export function renderRecursivelyAsync(json: object, input: object | Array<any> | string | number | boolean | null, execOptions?: ExecAsyncOptions): Promise<object | Array<any> | string | number | boolean | null>;

}
