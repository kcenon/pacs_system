import { expect, test } from '@playwright/test';
import {
  configureProtectedFrontend,
  directApiGet,
  legacyPhiTokens,
  legacyWebUrl,
  phiTokens,
  serverControl,
  signInProtected,
  signOutFromHeader,
} from './phi_support';

test.afterEach(async ({ request }) => {
  await serverControl(request, { cmd: 'reset_state' });
});

test(
  'V16 dashboard counts fetch zero patient or study rows across initial load and polls',
  { tag: '@positive' },
  async ({ page, request }) => {
    const seenUrls: string[] = [];
    const countsPayloads: Array<Record<string, unknown>> = [];

    page.on('request', (req) => {
      if (req.url().includes('/api/')) {
        seenUrls.push(req.url());
      }
    });
    page.on('response', async (res) => {
      if (res.url().includes('/api/v2/dashboard/counts') && res.status() === 200) {
        countsPayloads.push((await res.json()) as Record<string, unknown>);
      }
    });

    const expectedU1 = await directApiGet(request, '/api/v2/dashboard/counts', phiTokens.u1);
    expect(expectedU1.status).toBe(200);
    const u1Body = expectedU1.body as { total_patients: number; total_studies: number };
    expect(u1Body).toEqual({ total_patients: 2, total_studies: 3 });

    await signInProtected(page, phiTokens.u1, { fastPollIntervalMs: 800, slowPollIntervalMs: 5000 });
    await expect(page.getByTestId('stat-total-patients')).toHaveText('2');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('3');
    // System status remains healthy and independent of scoped counts
    await expect(page.getByText('Healthy').first()).toBeVisible();

    // Wait for at least one live successive poll on /api/v2/dashboard/counts
    await expect.poll(() => countsPayloads.length, { timeout: 10_000 }).toBeGreaterThanOrEqual(2);

    for (const payload of countsPayloads) {
      expect(Object.keys(payload).sort()).toEqual(['total_patients', 'total_studies']);
      expect(payload).not.toHaveProperty('data');
      expect(payload).not.toHaveProperty('rows');
    }
    expect(seenUrls.some((u) => u.includes('/api/v1/patients'))).toBe(false);
    expect(seenUrls.some((u) => u.includes('/api/v1/studies'))).toBe(false);
    expect(seenUrls.some((u) => u.includes('/api/v2/patients'))).toBe(false);
    expect(seenUrls.some((u) => u.includes('/api/v2/capabilities'))).toBe(true);
    expect(seenUrls.some((u) => u.includes('/api/v1/associations/active'))).toBe(true);

    // Genuine authorized zero counts (U0) render numeric 0 (distinct from unavailable error state)
    await signOutFromHeader(page);
    await signInProtected(page, phiTokens.u0);
    await expect(page.getByTestId('stat-total-patients')).toHaveText('0');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('0');
  }
);

test(
  'V16 dashboard denial and service failure never display unavailable counts as numeric zero',
  { tag: '@negative' },
  async ({ page, request }) => {
    // 1. Denied principal (UD -> 403 Forbidden on counts)
    const deniedCounts = page.waitForResponse((res) =>
      res.url().includes('/api/v2/dashboard/counts')
    );
    await signInProtected(page, phiTokens.ud);
    expect((await deniedCounts).status()).toBe(403);
    await expect(page.getByTestId('stat-total-patients')).toHaveText('Unavailable');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('Unavailable');
    await expect(page.getByRole('alert').first()).toContainText('does not allow viewing the counts');
    // System status remains separate and healthy even when patient counts are denied
    await expect(page.getByText('Healthy').first()).toBeVisible();

    // 2. Service failure (503 approval commit failure) on U1
    await signOutFromHeader(page);
    await serverControl(request, { cmd: 'arm_approval_fault', fault: 'commit_failure' });
    const failedCounts = page.waitForResponse((res) =>
      res.url().includes('/api/v2/dashboard/counts')
    );
    await signInProtected(page, phiTokens.u1);
    expect((await failedCounts).status()).toBe(503);
    await expect(page.getByTestId('stat-total-patients')).toHaveText('Unavailable');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('Unavailable');
    await expect(page.getByRole('alert').first()).toContainText('(503)');
  }
);

test(
  'V16 and V17 unsupported legacy server stops at capabilities with zero patient requests or v1 fallback',
  { tag: '@negative' },
  async ({ page, request }) => {
    const requestedUrls: string[] = [];
    page.on('request', (req) => {
      if (req.url().includes('/api/')) {
        requestedUrls.push(req.url());
      }
    });

    // Pre-seed a token signed for the live legacy_v1 server (which lacks /api/v2/capabilities)
    await configureProtectedFrontend(page, { protectedPatientReads: true });
    await page.addInitScript((token) => {
      sessionStorage.setItem('pacs.accessToken', token);
    }, legacyPhiTokens.u1);

    const capReply = page.waitForResponse((res) => res.url().includes('/api/v2/capabilities'));
    await page.goto(`${legacyWebUrl}/`);
    expect((await capReply).status()).toBe(404);
    await expect(page.getByTestId('stat-total-patients')).toHaveText('Unavailable');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('Unavailable');
    await expect(page.getByRole('alert').first()).toContainText('not supported');

    // Navigate to Patients on unsupported server: must stop before sending sensitive filter params (T064)
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page).toHaveURL(/\/patients$/);
    await expect(page.getByRole('heading', { name: 'Patients', exact: true })).toBeVisible();
    await expect(page.getByRole('alert')).toContainText('not supported');
    expect(requestedUrls.some((u) => u.includes('/api/v2/dashboard/counts'))).toBe(false);
    expect(requestedUrls.some((u) => u.includes('/api/v2/patients'))).toBe(false);
    expect(requestedUrls.some((u) => u.includes('/api/v1/patients'))).toBe(false);
    expect(requestedUrls.some((u) => u.includes('/api/v1/studies'))).toBe(false);

    // Conversely, legacy v1 route against protected v2 server is closed (403 ROUTE_CLOSED)
    const legacyDirect = await directApiGet(request, '/api/v1/patients', phiTokens.u1);
    expect(legacyDirect.status).toBe(403);
  }
);

test(
  'V17 differing list and detail permissions fetch separate reauthorized detail and omit unauthorized fields',
  { tag: '@positive' },
  async ({ page, request }) => {
    const apiRequests: string[] = [];
    page.on('request', (req) => {
      if (req.url().includes('/api/')) {
        apiRequests.push(req.url());
      }
    });

    // 1. U1: list has patient_id + patient_name (no birth_date/sex); detail adds birth_date only
    await signInProtected(page, phiTokens.u1);
    await page.getByRole('link', { name: 'Patients' }).click();
    const row1 = page.getByRole('row', { name: /TEST-001/ });
    await expect(row1).toContainText('SAMPLE^A');
    await expect(row1).not.toContainText('2000-01-01');

    const detailReply = page.waitForResponse(
      (res) => res.url().includes('/api/v2/patients/pref_') && res.request().method() === 'GET'
    );
    await row1.click();
    const reply = await detailReply;
    expect(reply.status()).toBe(200);
    const detailJson = (await reply.json()) as Record<string, unknown>;
    expect(detailJson).toHaveProperty('birth_date', '20000101');
    expect(detailJson).not.toHaveProperty('sex');
    expect(detailJson).not.toHaveProperty('pk');

    const fields = page.getByTestId('authorized-detail-fields');
    await expect(fields).toContainText('TEST-001');
    await expect(fields).toContainText('SAMPLE^A');
    await expect(fields).toContainText('2000-01-01');
    await expect(fields.locator('[data-field="sex"]')).toHaveCount(0);
    await expect(page.getByText('Studies and Series Access')).toBeVisible();
    // Zero unverified study or series child requests fired
    expect(apiRequests.some((u) => u.includes('/studies') || u.includes('/series'))).toBe(false);

    // 2. U2: list and detail both omit patient_name completely
    await signOutFromHeader(page);
    await signInProtected(page, phiTokens.u2);
    await page.getByRole('link', { name: 'Patients' }).click();
    const u2Row = page.getByRole('row', { name: /TEST-002/ });
    await expect(u2Row).toContainText('Not disclosed');
    await expect(u2Row).not.toContainText('SAMPLE^A');

    const u2DetailReply = page.waitForResponse((res) =>
      res.url().includes('/api/v2/patients/pref_')
    );
    await u2Row.click();
    const u2Res = await u2DetailReply;
    expect(u2Res.status()).toBe(200);
    const u2Json = (await u2Res.json()) as Record<string, unknown>;
    expect(u2Json).not.toHaveProperty('patient_name');
    expect(u2Json).not.toHaveProperty('birth_date');
    expect(u2Json).not.toHaveProperty('sex');
    await expect(page.getByTestId('authorized-detail-fields')).toContainText('TEST-002');
    await expect(page.getByTestId('authorized-detail-fields').locator('[data-field="patient_name"]')).toHaveCount(0);
    expect(await page.locator('main').innerText()).not.toContain('SAMPLE^A');

    // Independent same-subject check confirms U2 list omits patient_name
    const directU2 = await directApiGet(request, '/api/v2/patients', phiTokens.u2);
    expect(directU2.status).toBe(200);
    const rows = (directU2.body as { data: Array<Record<string, unknown>> }).data;
    expect(rows.every((r) => !Object.prototype.hasOwnProperty.call(r, 'patient_name'))).toBe(true);
  }
);

test(
  'V17 reauthorization on detail selection shows zero details after permission removal',
  { tag: '@negative' },
  async ({ page, request }) => {
    await signInProtected(page, phiTokens.u1);
    await page.getByRole('link', { name: 'Patients' }).click();
    const row1 = page.getByRole('row', { name: /TEST-001/ });
    await expect(row1).toContainText('SAMPLE^A');

    // Revoke U1 access to P1 (TEST-001) after the list was already rendered
    await serverControl(request, {
      cmd: 'remove_patient_permission',
      subject: 'U1',
      patient_key: 'p1',
    });

    const deniedDetail = page.waitForResponse((res) =>
      res.url().includes('/api/v2/patients/pref_')
    );
    await row1.click();
    expect((await deniedDetail).status()).toBe(404);

    // Detail view MUST show zero demographic fields and never fall back to the list row
    await expect(page.getByRole('alert')).toContainText('(404)');
    await expect(page.getByTestId('authorized-detail-fields')).toHaveCount(0);
    expect(await page.getByTestId('scoped-patient-detail').innerText()).not.toContain('SAMPLE^A');
    expect(await page.getByTestId('scoped-patient-detail').innerText()).not.toContain('TEST-001');
  }
);
