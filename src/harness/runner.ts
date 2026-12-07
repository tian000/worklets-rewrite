import type { Backend, Runtime } from '../contract/backend.ts';
import { releaseFreshPools, resetFreshPools, type Workload } from '../workloads/index.ts';
import { hostEnvironment, RECORD_TYPE, SCHEMA_VERSION, type BenchRecord } from './record.ts';
import { distribution } from './stats.ts';

export interface RunOptions {
  runId: string;
  warmupSamples: number;
  samples: number;
  buildConfiguration: string;
}

/**
 * Runs one workload against one backend on a fresh runtime.
 * Input construction happens in `prepare` and in the fresh pools, both
 * outside the timer. Timing covers only the sample function.
 */
export async function runWorkload(backend: Backend, workload: Workload, opts: RunOptions): Promise<BenchRecord> {
  const runtime = await backend.createRuntime(`bench-${workload.id}`);
  try {
    return await measure(backend, runtime, workload, opts);
  } finally {
    await backend.destroyRuntime(runtime);
    releaseFreshPools();
  }
}

async function measure(backend: Backend, runtime: Runtime, workload: Workload, opts: RunOptions): Promise<BenchRecord> {
  const base = {
    type: RECORD_TYPE,
    schemaVersion: SCHEMA_VERSION,
    runId: opts.runId,
    timestamp: new Date().toISOString(),
    backend: { name: backend.name, version: backend.version },
    environment: hostEnvironment(opts.buildConfiguration),
  } as const;

  if (workload.kind === 'scenario') {
    const { metrics, notes } = await workload.run(backend, runtime);
    return {
      ...base,
      workload: { id: workload.id, kind: 'scenario', description: workload.description },
      method: { warmupSamples: 0, samples: 1, opsPerSample: 1, timer: 'performance.now' },
      msPerOp: null,
      rawSampleMs: [],
      metrics: { ...metrics, ...prefixed(backend.stats()) },
      notes,
    };
  }

  const total = opts.warmupSamples + opts.samples;
  resetFreshPools(total * workload.opsPerSample);
  const sampleFn = workload.prepare(backend, runtime);
  const raw: number[] = [];
  for (let s = 0; s < total; s++) {
    const start = performance.now();
    const result = sampleFn(s);
    if (result instanceof Promise) {
      await result;
    }
    const elapsed = performance.now() - start;
    if (s >= opts.warmupSamples) {
      raw.push(elapsed);
    }
  }
  return {
    ...base,
    workload: {
      id: workload.id,
      kind: 'latency',
      mode: workload.mode,
      captures: workload.captures,
      description: workload.description,
    },
    method: {
      warmupSamples: opts.warmupSamples,
      samples: opts.samples,
      opsPerSample: workload.opsPerSample,
      timer: 'performance.now',
    },
    msPerOp: distribution(raw.map((ms) => ms / workload.opsPerSample)),
    rawSampleMs: raw,
    metrics: prefixed(backend.stats()),
    notes: [
      workload.mode === 'sync'
        ? `Each sample is ${workload.opsPerSample} sync calls; the distribution describes batch averages.`
        : 'Each sample is one async call with one request outstanding: latency, not throughput.',
      'Fresh inputs come from a pre-built pool; their allocation is outside the timer.',
    ],
  };
}

function prefixed(stats: Record<string, number>): Record<string, number> {
  const out: Record<string, number> = {};
  for (const [k, v] of Object.entries(stats)) {
    out[`backend.${k}`] = v;
  }
  return out;
}
