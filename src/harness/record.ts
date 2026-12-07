import os from 'node:os';
import type { Distribution } from './stats.ts';

export const RECORD_TYPE = 'worklets-rewrite-bench';
export const SCHEMA_VERSION = 1;

/** One line of JSONL output per workload. See docs/RESULT-SCHEMA.md. */
export interface BenchRecord {
  type: typeof RECORD_TYPE;
  schemaVersion: typeof SCHEMA_VERSION;
  runId: string;
  timestamp: string;
  backend: { name: string; version: string };
  environment: {
    engine: string;
    engineVersion: string;
    platform: string;
    arch: string;
    cpu: string;
    /** 'host' for Node runs; 'device' / 'simulator' / 'emulator' for app runs. */
    target: 'host' | 'device' | 'simulator' | 'emulator';
    buildConfiguration: string;
  };
  workload: {
    id: string;
    kind: 'latency' | 'scenario';
    mode?: 'sync' | 'async';
    captures?: 'fresh' | 'reused' | 'none';
    description: string;
  };
  method: {
    warmupSamples: number;
    samples: number;
    opsPerSample: number;
    timer: string;
  };
  /** Milliseconds per operation, distribution across samples. Null for scenarios without latency. */
  msPerOp: Distribution | null;
  /** Raw per-sample totals in milliseconds (not divided by opsPerSample). */
  rawSampleMs: number[];
  /** Scenario metrics and backend counters, e.g. liveHandlesAfter, heapUsedDeltaBytes. */
  metrics: Record<string, number>;
  notes: string[];
}

export function hostEnvironment(buildConfiguration: string): BenchRecord['environment'] {
  const cpus = os.cpus();
  return {
    engine: 'node',
    engineVersion: process.versions.node,
    platform: process.platform,
    arch: process.arch,
    cpu: cpus[0]?.model ?? 'unknown',
    target: 'host',
    buildConfiguration,
  };
}
