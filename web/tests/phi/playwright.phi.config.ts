import { defineConfig, devices } from '@playwright/test';

const output = process.env.PACS_PHI_OUTPUT ?? 'test-results-phi';

export default defineConfig({
  testDir: '.',
  outputDir: `${output}/artifacts`,
  workers: 1,
  fullyParallel: false,
  forbidOnly: true,
  retries: 0,
  timeout: 60_000,
  expect: { timeout: 15_000 },
  reporter: [['list'], ['json', { outputFile: `${output}/playwright-phi-report.json` }]],
  use: {
    baseURL: process.env.PACS_WEB_URL,
    trace: 'retain-on-failure',
    screenshot: 'only-on-failure',
    video: 'off',
  },
  projects: [{ name: 'chromium', use: { ...devices['Desktop Chrome'] } }],
});
