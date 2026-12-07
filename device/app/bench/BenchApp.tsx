/**
 * Benchmark screen: connects to device/scripts/run-bench.mjs over WebSocket,
 * runs the workloads it asks for, and streams one record per workload.
 *
 * Protocol (ours): app → {type:'hello', library:'bench', platform, platformVersion, dev, worklets}
 *                  driver → {type:'start', samples, warmup, only?}
 *                  app → {type:'log'|'record'|'done'|'error', ...}
 */
import React, { useEffect, useState } from 'react';
import { NativeModules, Platform, StyleSheet, Text, View } from 'react-native';

import { runAll } from './workloads';

const PORT = 8082;

function serverUrl(): string {
  const scriptURL: string | undefined = NativeModules.SourceCode?.getConstants?.()?.scriptURL;
  const match = scriptURL ? /^https?:\/\/([^/:]+)/.exec(scriptURL) : null;
  // Release builds embed the bundle; the driver sets up `adb reverse` on Android so localhost works.
  return `ws://${match ? match[1] : 'localhost'}:${PORT}`;
}

export default function BenchApp() {
  const [status, setStatus] = useState('connecting…');

  useEffect(() => {
    const ws = new WebSocket(serverUrl());
    const send = (msg: object) => ws.readyState === WebSocket.OPEN && ws.send(JSON.stringify(msg));
    ws.onopen = () => {
      setStatus('connected, waiting for start');
      send({
        type: 'hello',
        library: 'bench',
        platform: Platform.OS,
        platformVersion: String(Platform.Version),
        dev: __DEV__,
        worklets: require('react-native-worklets/package.json').version,
        hermes: (globalThis as any).HermesInternal?.getRuntimeProperties?.()?.['OSS Release Version'] ?? 'unknown',
      });
    };
    ws.onmessage = async (event) => {
      const msg = JSON.parse(String(event.data));
      if (msg.type !== 'start') return;
      try {
        await runAll(
          { samples: msg.samples, warmup: msg.warmup, only: msg.only },
          (record) => send({ type: 'record', record }),
          (text) => {
            setStatus(text);
            send({ type: 'log', text });
          }
        );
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
      <Text style={styles.title}>worklets-rewrite-bench</Text>
      <Text>{status}</Text>
    </View>
  );
}

const styles = StyleSheet.create({
  root: { flex: 1, alignItems: 'center', justifyContent: 'center', gap: 8 },
  title: { fontSize: 18, fontWeight: '600' },
});
