import { useSyncExternalStore } from 'react';

// Kept for the tab only: closing it ends the session. A token in storage is readable by any
// script on this origin, which is why the page loads no third-party script.
const STORAGE_KEY = 'pacs.accessToken';

export interface PacsFrontendConfig {
  protectedPatientReads?: boolean;
  fastPollIntervalMs?: number;
  slowPollIntervalMs?: number;
  patientPageSize?: number;
}

declare global {
  interface Window {
    __PACS_CONFIG__?: PacsFrontendConfig;
  }
}

function getRuntimeConfig(): PacsFrontendConfig | undefined {
  if (typeof window === 'undefined') {
    return undefined;
  }
  return window.__PACS_CONFIG__;
}

/**
 * Returns whether the protected /api/v2 patient read contract is enabled.
 * Kept opt-in (false by default) so existing v1 hosts continue functioning
 * while protected deployments enforce strict v2 capability pre-negotiation
 * with zero legacy fallback.
 */
export function isProtectedPatientReadMode(): boolean {
  const runtime = getRuntimeConfig()?.protectedPatientReads;
  if (typeof runtime === 'boolean') {
    return runtime;
  }
  return import.meta.env.VITE_PACS_PROTECTED_PATIENT_READS === 'true';
}

export function getFastPollIntervalMs(): number {
  const configured = getRuntimeConfig()?.fastPollIntervalMs;
  if (typeof configured === 'number' && Number.isFinite(configured) && configured >= 250) {
    return configured;
  }
  return 10000;
}

export function getSlowPollIntervalMs(): number {
  const configured = getRuntimeConfig()?.slowPollIntervalMs;
  if (typeof configured === 'number' && Number.isFinite(configured) && configured >= 250) {
    return configured;
  }
  return 30000;
}

export function getPatientPageSize(): number {
  const configured = getRuntimeConfig()?.patientPageSize;
  if (
    typeof configured === 'number' &&
    Number.isInteger(configured) &&
    configured >= 1 &&
    configured <= 100
  ) {
    return configured;
  }
  return 20;
}

let currentGeneration = 1;
let activeController = new AbortController();

const listeners = new Set<() => void>();
const resetHandlers = new Set<(nextGeneration: number) => void>();

function notify() {
  listeners.forEach((listener) => listener());
}

function subscribe(listener: () => void) {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}

function advanceGenerationAndReset() {
  const previousController = activeController;
  currentGeneration += 1;
  activeController = new AbortController();
  previousController.abort(new DOMException('Session generation changed', 'AbortError'));
  resetHandlers.forEach((handler) => {
    try {
      handler(currentGeneration);
    } catch {
      // Keep session teardown deterministic even if a reset hook throws.
    }
  });
}

if (typeof window !== 'undefined') {
  window.addEventListener('storage', (event) => {
    if (event.storageArea === window.localStorage && event.key === STORAGE_KEY) {
      window.localStorage.removeItem(STORAGE_KEY);
    }
  });
}

export function registerSessionResetHandler(
  handler: (nextGeneration: number) => void
): () => void {
  resetHandlers.add(handler);
  return () => {
    resetHandlers.delete(handler);
  };
}

export function getSessionGeneration(): number {
  return currentGeneration;
}

export function getSessionAbortSignal(): AbortSignal {
  return activeController.signal;
}

export function getAccessToken(): string | null {
  return sessionStorage.getItem(STORAGE_KEY);
}

/**
 * Activates a verified session token, advancing sessionGeneration and cancelling
 * any in-flight requests, retries, polls, or cached query state from the prior session.
 */
export function setAccessToken(token: string) {
  try {
    localStorage.removeItem(STORAGE_KEY);
  } catch {
    // Ignore storage restriction errors.
  }
  sessionStorage.setItem(STORAGE_KEY, token);
  advanceGenerationAndReset();
  notify();
}

/**
 * Unified teardown for manual logout and 401 session expiry/revocation.
 * When expectedGeneration is supplied, stale 401s from a superseded generation
 * are ignored so the newly signed-in session survives intact.
 */
export function endSession(expectedGeneration?: number): boolean {
  if (expectedGeneration !== undefined && expectedGeneration !== currentGeneration) {
    return false;
  }
  sessionStorage.removeItem(STORAGE_KEY);
  try {
    localStorage.removeItem(STORAGE_KEY);
  } catch {
    // Ignore storage restriction errors.
  }
  advanceGenerationAndReset();
  notify();
  return true;
}

export function clearAccessToken() {
  endSession();
}

export function useAccessToken(): string | null {
  return useSyncExternalStore(subscribe, getAccessToken);
}

export function useSessionGeneration(): number {
  return useSyncExternalStore(subscribe, getSessionGeneration);
}
