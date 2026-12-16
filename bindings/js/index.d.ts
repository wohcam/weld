/// <reference types="node" />

export type Bytes = Buffer | Uint8Array;

export declare const ErrorCode: Readonly<{
  INVALID_PATCH: 1; UNSUPPORTED: 2; LIMITS: 3; OLD_MISMATCH: 4; NEW_MISMATCH: 5; IO: 6; EXISTS: 7; CANCELLED: 8;
  OUT_OF_MEMORY: 9; INVALID_ARGUMENT: 10; BUSY: 11; INTERNAL: 12;
}>;
export declare const Phase: Readonly<{
  SEARCH: 0; ENCODE: 1; CHECK: 2; REBUILD: 3; WRITE: 4; SCAN: 5; STAGE: 6; COMMIT: 7;
}>;
export declare const Profile: Readonly<{ BALANCED: 0; FAST: 1; MAX: 2 }>;
export declare const Codec: Readonly<{ DEFAULT: 0; ZSTD: 1; LZMA2: 2; LZ4: 3; RAW: 4 }>;

/** Thrown, or rejected with, when a call fails. */
export interface WeldError extends Error {
  weldCode: number;
  /** Bytes of the patch read when the error was found; 0 when the patch is not involved. */
  offset: number;
}

export interface Progress {
  phase: number;
  done: number;
  total: number;
}

/** Stops the calls given it. Once requested, it stays requested. */
export declare class Cancel {
  constructor();
  request(): void;
}

export interface DiffOptions {
  profile?: number;
  /** 1 to 22, or 0 for the profile's. */
  level?: number;
  /** LZMA2 for the max profile and zstd for the others unless set. */
  codec?: number;
  /** 0 uses every core. */
  threads?: number;
  memoryBudget?: number;
  executableAware?: boolean;
  transformStreams?: boolean;
  cancel?: Cancel;
  /** Asynchronous calls only: called on the event loop as weld reports. */
  progress?: (progress: Progress) => void;
}

export interface ApplyOptions {
  /** 0 uses every core. */
  threads?: number;
  /** Heap bytes apply may allocate, or 0 for a safe share of physical memory. */
  memoryLimit?: number;
  verifyOld?: boolean;
  cancel?: Cancel;
  /** Asynchronous calls only: called on the event loop as weld reports. */
  progress?: (progress: Progress) => void;
}

export interface PatchInfo {
  version: number; oldSize: number; newSize: number; oldHash: Buffer; newHash: Buffer; hashSize: number;
  chunks: number; memory: number; executableAware: boolean; executableFormat: number; instructionSet: number;
  executableElements: number; mapBlocks: number; changedFields: number; executableRules: number;
  compressedStreams: number;
}

export interface TreeInfo {
  files: number; folders: number; links: number; kept: number; copied: number; rebuilt: number; removed: number;
  read: number; patch: PatchInfo;
}

export declare function version(): string;
export declare function diff(oldData: Bytes, newData: Bytes, options?: DiffOptions): Buffer;
export declare function diffAsync(oldData: Bytes, newData: Bytes, options?: DiffOptions): Promise<Buffer>;
export declare function inspect(patch: Bytes): PatchInfo;
export declare function verify(patch: Bytes): PatchInfo;
export declare function apply(oldData: Bytes, patch: Bytes, options?: ApplyOptions): Buffer;
export declare function applyAsync(oldData: Bytes, patch: Bytes, options?: ApplyOptions): Promise<Buffer>;
export declare function diffFile(oldPath: string, newPath: string, patchPath: string,
  options?: DiffOptions & { overwrite?: boolean }): void;
export declare function applyFile(oldPath: string, patchPath: string, newPath: string,
  options?: ApplyOptions & { overwrite?: boolean }): void;
export declare function applyInPlace(path: string, patchPath: string, options?: ApplyOptions): void;
export declare function inspectFile(patchPath: string): PatchInfo;
export declare function verifyFile(patchPath: string, oldPath?: string | null, options?: ApplyOptions): PatchInfo;
export declare function diffTree(oldTree: string, newTree: string, patchPath: string,
  options?: DiffOptions & { overwrite?: boolean; times?: boolean }): void;
export declare function applyTree(tree: string, patchPath: string, options?: ApplyOptions & { backup?: boolean }): void;
export declare function rollbackTree(tree: string): void;
export declare function inspectTree(patchPath: string): TreeInfo;
export declare function verifyTree(patchPath: string, oldTree?: string | null, options?: ApplyOptions): TreeInfo;
