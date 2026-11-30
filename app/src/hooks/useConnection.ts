import { useCallback, useEffect, useRef, useState } from 'react';
import { Capacitor } from '@capacitor/core';
import { Connection, type ConnStatus, type DeviceLink } from '../protocol/connection';
import { WebBleLink } from '../protocol/ble_web';
import { NativeBleLink } from '../protocol/ble_native';
import { MockConnection } from '../protocol/mock_connection';
import { isDebugMode, setDebugMode } from '../protocol/debug';
import type { DeviceInfo } from '../protocol/messages';

export type Transport = 'ws' | 'ble' | 'demo';

const TRANSPORT_KEY = 'mk.transport';
export const URL_KEY = 'mk.url';
export const TOKEN_KEY = 'mk.token';

export function isServedByEsp(): boolean {
  return (
    location.protocol === 'http:' &&
    !['localhost', '127.0.0.1', ''].includes(location.hostname)
  );
}

export function defaultWsUrl(): string {
  if (isServedByEsp()) {
    return `ws://${location.host}/ws`;
  }
  return 'ws://pockethid.local/ws';
}

export function savedWsUrl(): string {
  try {
    return localStorage.getItem(URL_KEY) ?? defaultWsUrl();
  } catch {
    return defaultWsUrl();
  }
}

export function getEspHttpBase(wsUrl?: string): string | null {
  if (isServedByEsp()) return '';
  if (!wsUrl) return null;
  try {
    const u = new URL(wsUrl.trim());
    if (u.protocol === 'ws:' || u.protocol === 'wss:') {
      const proto = u.protocol === 'wss:' ? 'https:' : 'http:';
      return `${proto}//${u.host}`;
    }
  } catch {
    // invalid URL
  }
  return null;
}

export function currentTransport(): Transport {
  try {
    if (isDebugMode()) return 'demo';
    const t = localStorage.getItem(TRANSPORT_KEY);
    if (t === 'ble' || t === 'ws') return t;
  } catch {
    // storage unavailable
  }
  if (!Capacitor.isNativePlatform() && location.protocol === 'https:') {
    return 'ble';
  }
  return 'ws';
}

function persistTransport(t: Transport) {
  try {
    if (t === 'demo') {
      setDebugMode(true);
      localStorage.removeItem(TRANSPORT_KEY);
    } else {
      setDebugMode(false);
      localStorage.setItem(TRANSPORT_KEY, t);
    }
  } catch {
    // storage unavailable
  }
}

function createLink(t: Transport): DeviceLink {
  switch (t) {
    case 'demo':
      return new MockConnection();
    case 'ble':
      // Web Bluetooth is unavailable in native WebView: use the Capacitor plugin
      return Capacitor.isNativePlatform() ? new NativeBleLink() : new WebBleLink();
    default:
      return new Connection();
  }
}

export interface ToastMsg {
  id: number;
  text: string;
  kind: 'info' | 'error';
}

export function useConnection() {
  const [transport, setTransportState] = useState<Transport>(currentTransport);
  const [conn, setConn] = useState<DeviceLink>(() => createLink(currentTransport()));

  const [status, setStatus] = useState<ConnStatus>('idle');
  const [statusDetail, setStatusDetail] = useState<string | undefined>();
  const [device, setDevice] = useState<DeviceInfo | null>(null);
  const [sessionActive, setSessionActive] = useState(false);
  const [toast, setToast] = useState<ToastMsg | null>(null);

  const toastTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
  const toastSeq = useRef(0);
  const autoTriedRef = useRef(false);
  const sessionActiveRef = useRef(false);

  const showToast = useCallback((text: string, kind: 'info' | 'error' = 'info') => {
    if (toastTimer.current) clearTimeout(toastTimer.current);
    const id = ++toastSeq.current;
    setToast({ id, text, kind });
    toastTimer.current = setTimeout(() => {
      setToast((cur) => (cur?.id === id ? null : cur));
    }, kind === 'error' ? 4000 : 2200);
  }, []);

  useEffect(() => {
    return () => {
      if (toastTimer.current) clearTimeout(toastTimer.current);
    };
  }, []);

  useEffect(() => {
    conn.setCallbacks({
      onStatus: (s, detail) => {
        setStatus(s);
        setStatusDetail(detail);
        if (s === 'ready') {
          sessionActiveRef.current = true;
          setSessionActive(true);
        } else if (s === 'closed') {
          sessionActiveRef.current = false;
          setSessionActive(false);
          setDevice(null);
        } else if (s === 'error' && detail && sessionActiveRef.current) {
          showToast(detail, 'error');
        }
      },
      onDeviceInfo: setDevice,
      onError: (msg) => showToast(msg, 'error'),
    });

    // Transparent auto-connect when the PWA is served directly from the ESP32
    if (!autoTriedRef.current && transport === 'ws' && isServedByEsp()) {
      autoTriedRef.current = true;
      const savedUrl = savedWsUrl();
      const savedToken = localStorage.getItem(TOKEN_KEY) ?? '';
      conn.connect(savedUrl, savedToken);
    }

    return () => {
      conn.setCallbacks({});
      conn.disconnect();
    };
  }, [conn, transport, showToast]);

  const switchTransport = useCallback(
    (next: Transport) => {
      if (next === transport) return;
      persistTransport(next);
      setStatus('idle');
      setStatusDetail(undefined);
      setDevice(null);
      sessionActiveRef.current = false;
      setSessionActive(false);
      setTransportState(next);
      setConn(createLink(next));
    },
    [transport]
  );

  const disconnect = useCallback(() => {
    conn.disconnect();
    sessionActiveRef.current = false;
    setSessionActive(false);
    setDevice(null);
  }, [conn]);

  return {
    conn,
    status,
    statusDetail,
    device,
    transport,
    sessionActive,
    toast,
    showToast,
    switchTransport,
    disconnect,
  };
}
