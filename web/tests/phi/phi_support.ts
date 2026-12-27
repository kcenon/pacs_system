import { readFileSync } from 'node:fs';
import { expect, type APIRequestContext, type Page } from '@playwright/test';

function required(name: string): string {
  const value = process.env[name];
  if (!value) {
    throw new Error(`${name} is not set; run via validation/phi/capture_m5_evidence.py`);
  }
  return value;
}

export interface PhiTokens {
  u1: string;
  u1_revoke: string;
  u1_delayed_401: string;
  u2: string;
  u0: string;
  ud: string;
  ua: string;
  expired: string;
  no_exp: string;
  no_scope: string;
  wrong_purpose: string;
}

export interface FrontendOverrides {
  protectedPatientReads?: boolean;
  fastPollIntervalMs?: number;
  slowPollIntervalMs?: number;
  patientPageSize?: number;
}

export const phiTokens = JSON.parse(
  readFileSync(required('PACS_PHI_TOKENS_FILE'), 'utf8')
) as PhiTokens;
export const legacyPhiTokens = JSON.parse(
  readFileSync(required('PACS_PHI_LEGACY_TOKENS_FILE'), 'utf8')
) as PhiTokens;
export const apiUrl = required('PACS_API_URL');
export const controlUrl = required('PACS_CONTROL_URL');
export const legacyWebUrl = required('PACS_LEGACY_WEB_URL');
export const serverProfile = process.env.PACS_PHI_PROFILE ?? 'baseline_b';

/**
 * Queries the real server directly using the exact principal token under test
 * (never defaults to an administrator identity).
 */
export async function directApiGet(
  request: APIRequestContext,
  path: string,
  token: string
): Promise<{ status: number; headers: Record<string, string>; body: unknown }> {
  const reply = await request.get(`${apiUrl}${path}`, {
    headers: {
      Authorization: `Bearer ${token}`,
      'X-PACS-Request-Ref': `direct-${Date.now()}`,
    },
  });
  const text = await reply.text();
  let body: unknown = text;
  try {
    body = JSON.parse(text);
  } catch {
    // Keep raw text when body is not JSON.
  }
  return { status: reply.status(), headers: reply.headers(), body };
}

/** Sends a control command to the real C++ phi_protected_web_server bridge. */
export async function serverControl(
  request: APIRequestContext,
  command: Record<string, unknown>
): Promise<Record<string, unknown>> {
  const reply = await request.post(`${controlUrl}/ctl`, {
    data: command,
  });
  expect(reply.ok()).toBe(true);
  return (await reply.json()) as Record<string, unknown>;
}

/** Injects runtime frontend config before page scripts execute. */
export async function configureProtectedFrontend(
  page: Page,
  overrides: FrontendOverrides = {}
): Promise<void> {
  const config: FrontendOverrides = {
    protectedPatientReads: true,
    ...overrides,
  };
  await page.addInitScript((cfg: FrontendOverrides) => {
    (window as unknown as { __PACS_CONFIG__?: FrontendOverrides }).__PACS_CONFIG__ = cfg;
  }, config);
}

/** Signs in through the real /sign-in page using a real RS256 bearer token. */
export async function signInProtected(
  page: Page,
  token: string,
  overrides: FrontendOverrides = {}
): Promise<void> {
  await configureProtectedFrontend(page, overrides);
  await page.goto('/sign-in');
  await page.getByLabel('Access token').fill(token);
  await page.getByRole('button', { name: 'Sign in' }).click();
  await expect(page.getByRole('heading', { name: 'Dashboard' })).toBeVisible();
}

export async function signOutFromHeader(page: Page): Promise<void> {
  await page.getByRole('button', { name: 'Sign out' }).click();
  await expect(page).toHaveURL(/\/sign-in$/);
}
