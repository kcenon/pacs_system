import { expect, test } from '@playwright/test';
import {
  configureProtectedFrontend,
  directApiGet,
  phiTokens,
  serverControl,
  signInProtected,
  signOutFromHeader,
} from './phi_support';

test.afterEach(async ({ request }) => {
  await serverControl(request, { cmd: 'reset_state' });
});

test(
  'V37 real traffic and DOM verify visible sets, prefix/Korean/ID search, pagination, and separate detail',
  { tag: '@positive' },
  async ({ page, request }) => {
    // Verify U1 visible set against independent same-subject query
    const directU1 = await directApiGet(request, '/api/v2/patients', phiTokens.u1);
    expect(directU1.status).toBe(200);
    const u1Data = (directU1.body as { data: Array<{ patient_id: string }>; pagination: { total: number } });
    expect(u1Data.pagination.total).toBe(2);

    // Use patientPageSize=1 to exercise deterministic multi-page pagination over W03 fixture
    await signInProtected(page, phiTokens.u1, { patientPageSize: 1 });
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page.getByText('Total: 2 patients')).toBeVisible();
    await expect(page.getByText('Page 1 of 2')).toBeVisible();
    await expect(page.getByRole('row', { name: /TEST-001/ })).toBeVisible();
    await expect(page.getByRole('row', { name: /TEST-002/ })).toHaveCount(0);

    // Advance to page 2 -> TEST-003 (Korean synthetic name)
    await page.getByRole('button', { name: 'Next' }).click();
    await expect(page.getByText('Page 2 of 2')).toBeVisible();
    await expect(page.getByRole('row', { name: /TEST-003/ })).toContainText('합성^시험');

    // Search by prefix (SAMPLE)
    const prefixResp = page.waitForResponse((res) =>
      res.url().includes('/api/v2/patients?') && res.url().includes('patient_name=SAMPLE')
    );
    await page.getByLabel('Search patients').fill('SAMPLE');
    expect((await prefixResp).status()).toBe(200);
    await expect(page.getByRole('row', { name: /TEST-001/ })).toBeVisible();
    await expect(page.getByRole('row', { name: /TEST-003/ })).toHaveCount(0);

    // Search by Korean UTF-8 name
    await page.getByLabel('Search patients').fill('합성');
    await expect(page.getByRole('row', { name: /TEST-003/ })).toContainText('합성^시험');
    await expect(page.getByRole('row', { name: /TEST-001/ })).toHaveCount(0);

    // U2 searches by patient_id (permitted) and sees TEST-003 without patient_name
    await signOutFromHeader(page);
    await signInProtected(page, phiTokens.u2);
    await page.getByRole('link', { name: 'Patients' }).click();
    await page.getByLabel('Search field').selectOption('patient_id');
    const idResp = page.waitForResponse((res) =>
      res.url().includes('/api/v2/patients?') && res.url().includes('patient_id=TEST-003')
    );
    await page.getByLabel('Search patients').fill('TEST-003');
    expect((await idResp).status()).toBe(200);
    await expect(page.getByRole('row', { name: /TEST-003/ })).toContainText('Not disclosed');
    await expect(page.getByRole('row', { name: /TEST-002/ })).toHaveCount(0);

    // UA sees all 3 patients and detail includes sex
    await signOutFromHeader(page);
    const directUa = await directApiGet(request, '/api/v2/dashboard/counts', phiTokens.ua);
    expect(directUa.body).toEqual({ total_patients: 3, total_studies: 4 });
    await signInProtected(page, phiTokens.ua);
    await expect(page.getByTestId('stat-total-patients')).toHaveText('3');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('4');
    await page.getByRole('link', { name: 'Patients' }).click();
    await page.getByRole('row', { name: /TEST-002/ }).click();
    await expect(page.getByTestId('authorized-detail-fields').locator('[data-field="sex"]')).toContainText('O');
  }
);

test(
  'V38 manual logout, 401 revocation, expired token, and 403 refusal isolate session state',
  { tag: '@negative' },
  async ({ page, request }) => {
    // 1. Expired and missing-exp tokens rejected at sign-in
    await configureProtectedFrontend(page, { protectedPatientReads: true });
    await page.goto('/sign-in');
    await page.getByLabel('Access token').fill(phiTokens.expired);
    await page.getByRole('button', { name: 'Sign in' }).click();
    await expect(page.getByRole('alert')).toContainText('refused this token');

    await page.getByLabel('Access token').fill(phiTokens.no_exp);
    await page.getByRole('button', { name: 'Sign in' }).click();
    await expect(page.getByRole('alert')).toContainText('refused this token');

    // 2. Live 401 on revoked session triggers unified cleanup and returns to /sign-in
    await signInProtected(page, phiTokens.u1_revoke);
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page.getByRole('row', { name: /TEST-001/ })).toBeVisible();
    await serverControl(request, { cmd: 'revoke_session', session_id: 'sess-u1-revoke' });
    const revokedResp = page.waitForResponse((res) => res.url().includes('/api/v2/patients'));
    await page.getByLabel('Search patients').fill('SAMPLE');
    expect((await revokedResp).status()).toBe(401);
    await expect(page).toHaveURL(/\/sign-in$/);
    expect(await page.evaluate(() => sessionStorage.getItem('pacs.accessToken'))).toBeNull();

    // 3. 403 Forbidden (U2 filtering by patient_name) removes affected list rows WITHOUT signing U2 out
    await signInProtected(page, phiTokens.u2);
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();

    const forbiddenFilter = page.waitForResponse(
      (res) => res.url().includes('/api/v2/patients?') && res.url().includes('patient_name=')
    );
    await page.getByLabel('Search patients').fill('SAMPLE');
    expect((await forbiddenFilter).status()).toBe(403);
    await expect(page.getByRole('alert')).toContainText('does not allow viewing patients');
    // Previously visible rows removed, yet U2 stays signed in
    await expect(page.getByRole('row', { name: /TEST-002/ })).toHaveCount(0);
    await expect(page).toHaveURL(/\/patients$/);
    expect(await page.evaluate(() => sessionStorage.getItem('pacs.accessToken'))).toBe(phiTokens.u2);

    // Clearing the forbidden filter lets U2 continue using the surviving session
    await page.getByLabel('Search patients').fill('');
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();
  }
);

test(
  'V38 account replacement discards delayed old 200 response and ignores delayed old 401',
  { tag: '@negative' },
  async ({ page, request }) => {
    // Part A: Delayed old 200 response from U1 cannot enter U2's session
    await signInProtected(page, phiTokens.u1);
    await serverControl(request, { cmd: 'hold_next_subject_request', subject: 'U1' });
    await page.getByRole('link', { name: 'Patients' }).click();

    const heldA = await serverControl(request, { cmd: 'wait_held', min_count: 1, timeout_ms: 8000 });
    expect(heldA.ok).toBe(true);

    // Sign out U1 and sign in as U2 while U1's request is still parked in C++ rest_server
    await signOutFromHeader(page);
    await page.getByLabel('Access token').fill(phiTokens.u2);
    await page.getByRole('button', { name: 'Sign in' }).click();
    await expect(page.getByRole('heading', { name: 'Dashboard' })).toBeVisible();
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();

    // Release U1's delayed 200 OK response
    await serverControl(request, { cmd: 'release_held' });
    await page.waitForTimeout(300);
    await expect(page.getByRole('row', { name: /TEST-001/ })).toHaveCount(0);
    expect(await page.locator('main').innerText()).not.toContain('SAMPLE^A');
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();

    // Part B: Delayed old 401 from revoked U1 cannot sign out U2's new session
    await signOutFromHeader(page);
    await signInProtected(page, phiTokens.u1_delayed_401);
    await serverControl(request, { cmd: 'hold_next_subject_request', subject: 'U1' });
    await page.getByRole('link', { name: 'Patients' }).click();

    const heldB = await serverControl(request, { cmd: 'wait_held', min_count: 1, timeout_ms: 8000 });
    expect(heldB.ok).toBe(true);

    // Replace account with U2 before releasing U1's request as a revoked 401
    await signOutFromHeader(page);
    await page.getByLabel('Access token').fill(phiTokens.u2);
    await page.getByRole('button', { name: 'Sign in' }).click();
    await expect(page.getByRole('heading', { name: 'Dashboard' })).toBeVisible();
    await page.getByRole('link', { name: 'Patients' }).click();
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();

    await serverControl(request, {
      cmd: 'release_held',
      revoke_session_id: 'sess-u1-delayed-401',
    });
    await page.waitForTimeout(300);

    // U2's session MUST survive the delayed 401
    await expect(page).toHaveURL(/\/patients$/);
    expect(await page.evaluate(() => sessionStorage.getItem('pacs.accessToken'))).toBe(phiTokens.u2);
    await expect(page.getByRole('row', { name: /TEST-002/ })).toBeVisible();
  }
);

test(
  'V39 history navigation, reload, multi-tab isolation, storage, HTTP vs app caches, and offline recovery',
  { tag: '@positive' },
  async ({ context, page }) => {
    const v2CacheHeaders: string[] = [];
    page.on('response', (res) => {
      if (res.url().includes('/api/v2/')) {
        v2CacheHeaders.push(res.headers()['cache-control'] ?? '');
      }
    });

    // 1. U1 signs in, opens detail, signs out -> history back/forward & reload cannot resurrect data
    await signInProtected(page, phiTokens.u1);
    await page.getByRole('link', { name: 'Patients' }).click();
    await page.getByRole('row', { name: /TEST-001/ }).click();
    await expect(page.getByTestId('authorized-detail-fields')).toContainText('SAMPLE^A');

    // Every /api/v2 response carried Cache-Control: no-store
    expect(v2CacheHeaders.length).toBeGreaterThanOrEqual(3);
    expect(v2CacheHeaders.every((h) => h.toLowerCase().includes('no-store'))).toBe(true);

    await signOutFromHeader(page);
    await page.goBack();
    await expect(page).toHaveURL(/\/sign-in$/);
    await page.reload();
    await expect(page).toHaveURL(/\/sign-in$/);
    expect(await page.locator('body').innerText()).not.toContain('SAMPLE^A');

    // Browser storage & Cache Storage inspection: zero tokens/PHI in localStorage, cookies, or Cache API
    const storageAudit = await page.evaluate(async () => {
      const cacheNames = 'caches' in window ? await caches.keys() : [];
      return {
        sessionToken: sessionStorage.getItem('pacs.accessToken'),
        localKeys: Object.keys(localStorage),
        cookies: document.cookie,
        cacheNames,
      };
    });
    expect(storageAudit.sessionToken).toBeNull();
    expect(storageAudit.localKeys.filter((k) => k.includes('token') || k.includes('patient'))).toEqual([]);
    expect(storageAudit.cookies).toBe('');
    expect(storageAudit.cacheNames).toEqual([]);

    // 2. Multi-tab isolation: Tab 1 (U1) and Tab 2 (U2) stay isolated via tab-scoped sessionStorage
    await signInProtected(page, phiTokens.u1);
    const tab2 = await context.newPage();
    try {
      await configureProtectedFrontend(tab2, { protectedPatientReads: true });
      await tab2.goto('/patients');
      await expect(tab2).toHaveURL(/\/sign-in$/);

      await signInProtected(tab2, phiTokens.u2);
      await tab2.getByRole('link', { name: 'Patients' }).click();
      await expect(tab2.getByRole('row', { name: /TEST-002/ })).toBeVisible();
      expect(await tab2.locator('main').innerText()).not.toContain('SAMPLE^A');
    } finally {
      await tab2.close();
    }

    // 3. Offline recovery: offline shows Unavailable (never 0), coming back online recovers live counts
    await context.setOffline(true);
    try {
      await page.getByRole('button', { name: 'Refresh' }).click();
      await expect(page.getByTestId('stat-total-patients')).toHaveText('Unavailable');
      await expect(page.getByTestId('stat-total-studies')).toHaveText('Unavailable');
    } finally {
      await context.setOffline(false);
    }
    await page.getByRole('button', { name: 'Refresh' }).click();
    await expect(page.getByTestId('stat-total-patients')).toHaveText('2');
    await expect(page.getByTestId('stat-total-studies')).toHaveText('3');
  }
);

test(
  'V40 keyboard navigation, logical reading order, accessibility tree, and zero page errors',
  { tag: '@positive' },
  async ({ page }) => {
    const pageErrors: string[] = [];
    page.on('pageerror', (err) => pageErrors.push(err.message));

    await configureProtectedFrontend(page, { protectedPatientReads: true });
    await page.goto('/sign-in');

    // Keyboard sign-in flow
    const tokenInput = page.getByLabel('Access token');
    await tokenInput.focus();
    await tokenInput.fill(phiTokens.u1);
    await page.keyboard.press('Tab');
    await expect(page.getByRole('button', { name: 'Sign in' })).toBeFocused();
    await page.keyboard.press('Enter');
    await expect(page.getByRole('heading', { name: 'Dashboard' })).toBeVisible();

    // Verify logical landmark structure & reading order (banner -> navigation -> main)
    const landmarks = await page.evaluate(() => {
      const header = document.querySelector('header');
      const nav = document.querySelector('aside, nav');
      const main = document.querySelector('main');
      const h1 = document.querySelector('h1');
      const h2 = document.querySelector('h2');
      return {
        hasHeader: Boolean(header),
        hasNav: Boolean(nav),
        hasMain: Boolean(main),
        h1Text: h1?.textContent?.trim() ?? '',
        h2Text: h2?.textContent?.trim() ?? '',
        headerBeforeMain:
          Boolean(header && main) &&
          Boolean(header!.compareDocumentPosition(main!) & Node.DOCUMENT_POSITION_FOLLOWING),
      };
    });
    expect(landmarks.hasHeader).toBe(true);
    expect(landmarks.hasNav).toBe(true);
    expect(landmarks.hasMain).toBe(true);
    expect(landmarks.h1Text).toBe('PACS Administration');
    expect(landmarks.h2Text).toBe('Dashboard');
    expect(landmarks.headerBeforeMain).toBe(true);

    // Navigate to Patients and open detail using keyboard Enter on the focusable row
    await page.getByRole('link', { name: 'Patients' }).focus();
    await page.keyboard.press('Enter');
    await expect(page.getByRole('heading', { name: 'Patients' })).toBeVisible();

    const firstRow = page.getByRole('row', { name: /TEST-001/ });
    await expect(firstRow).toBeVisible();
    await firstRow.focus();
    await expect(firstRow).toBeFocused();
    await page.keyboard.press('Enter');

    await expect(page.getByTestId('authorized-detail-fields')).toContainText('2000-01-01');

    // Inspect Playwright ARIA accessibility snapshot of main detail region
    const ariaTree = await page.locator('main').ariaSnapshot();
    expect(ariaTree).toContain('button "Back to Patient List"');
    expect(ariaTree).toContain('Studies and Series Access');

    // Return to list and sign out via keyboard
    await page.getByRole('button', { name: 'Back to Patient List' }).focus();
    await page.keyboard.press('Enter');
    await expect(page.getByRole('heading', { name: 'Patients' })).toBeVisible();

    await page.getByRole('button', { name: 'Sign out' }).focus();
    await page.keyboard.press('Enter');
    await expect(page).toHaveURL(/\/sign-in$/);
    expect(pageErrors).toEqual([]);
  }
);
