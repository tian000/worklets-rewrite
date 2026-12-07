/**
 * Gates screen: connects to device/scripts/run-gates.mjs over WebSocket and runs the
 * device regression gates (gates.tsx) one after another.
 *
 * Protocol: app → {type:'hello', library:'gates', platform, platformVersion, dev, worklets, hermes}
 *           driver → {type:'start', only?}
 *           app → {type:'gate-start', id} … {type:'sample', label} ← {type:'sampled', label}
 *                 … {type:'gate', id, metrics, absolute, phases} … {type:'log', text} … {type:'done'}
 * The driver measures memory and per-thread CPU from outside the process at each sample.
 */
import React, { useEffect, useRef, useState } from 'react';
import { NativeModules, Platform, StyleSheet, Text, View } from 'react-native';

import { GATES, type GateContext, type GateResult } from './gates';

const PORT = 8082;

function serverUrl(): string {
  const scriptURL: string | undefined = NativeModules.SourceCode?.getConstants?.()?.scriptURL;
  const match = scriptURL ? /^https?:\/\/([^/:]+)/.exec(scriptURL) : null;
  // Release builds embed the bundle; the driver sets up `adb reverse` on Android so localhost works.
  return `ws://${match ? match[1] : 'localhost'}:${PORT}`;
}

type Running = { id: string; key: number; Component: (typeof GATES)[number]['Component']; ctx: GateContext; onDone(r: GateResult): void };

export default function GatesApp() {
  const [status, setStatus] = useState('connecting…');
  const [running, setRunning] = useState<Running | null>(null);
  const pendingSamples = useRef(new Map<string, () => void>());

  useEffect(() => {
    const ws = new WebSocket(serverUrl());
    const send = (msg: object) => ws.readyState === WebSocket.OPEN && ws.send(JSON.stringify(msg));
    const log = (text: string) => {
      setStatus(text);
      send({ type: 'log', text });
    };
    const ctx: GateContext = {
      log,
      sample: (label) =>
        new Promise<void>((resolve) => {
          pendingSamples.current.set(label, resolve);
          send({ type: 'sample', label });
        }),
    };

    ws.onopen = () => {
      setStatus('connected, waiting for start');
      send({
        type: 'hello',
        library: 'gates',
        platform: Platform.OS,
        platformVersion: String(Platform.Version),
        dev: __DEV__,
        worklets: require('react-native-worklets/package.json').version,
        hermes: (globalThis as any).HermesInternal?.getRuntimeProperties?.()?.['OSS Release Version'] ?? 'unknown',
      });
    };
    ws.onmessage = async (event) => {
      const msg = JSON.parse(String(event.data));
      if (msg.type === 'sampled') {
        const resolve = pendingSamples.current.get(msg.label);
        pendingSamples.current.delete(msg.label);
        resolve?.();
        return;
      }
      if (msg.type !== 'start') return;
      const only: string[] | undefined = msg.only;
      try {
        let key = 0;
        for (const gate of GATES) {
          if (only && !only.includes(gate.id)) continue; // the driver sends exact ids
          log(`running ${gate.id}`);
          send({ type: 'gate-start', id: gate.id });
          const result = await new Promise<GateResult>((resolve) =>
            setRunning({ id: gate.id, key: ++key, Component: gate.Component, ctx, onDone: resolve })
          );
          setRunning(null);
          send({ type: 'gate', id: gate.id, ...result });
          await new Promise<void>((r) => setTimeout(() => r(), 500));
        }
        setStatus('done');
        send({ type: 'done' });
      } catch (e) {
        const err = e as Error;
        setStatus(`error: ${err.message}`);
        send({ type: 'error', message: err.message, stack: err.stack });
      }
    };
    ws.onerror = () => setStatus(`cannot reach ${serverUrl()}`);
    return () => ws.close();
  }, []);

  return (
    <View style={styles.root}>
      <Text style={styles.title}>worklets-rewrite-bench gates</Text>
      <Text>{status}</Text>
      {running ? <running.Component key={running.key} ctx={running.ctx} onDone={running.onDone} /> : null}
    </View>
  );
}

const styles = StyleSheet.create({
  root: { flex: 1, alignItems: 'center', paddingTop: 48, gap: 8 },
  title: { fontSize: 18, fontWeight: '600' },
});
