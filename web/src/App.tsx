import { BrowserRouter, Navigate, Outlet, Routes, Route } from 'react-router-dom';
import { QueryClient, QueryClientProvider } from '@tanstack/react-query';
import { Layout } from '@/components/layout/Layout';
import { ToastProvider } from '@/components/ui/toast';
import { ApiRequestError, StaleSessionResponseError } from '@/api/client';
import {
  registerSessionResetHandler,
  useAccessToken,
  useSessionGeneration,
} from '@/lib/session';
import { DashboardPage } from '@/pages/DashboardPage';
import { PatientsPage } from '@/pages/PatientsPage';
import { WorklistPage } from '@/pages/WorklistPage';
import { AuditPage } from '@/pages/AuditPage';
import { ConfigPage } from '@/pages/ConfigPage';
import { AssociationsPage } from '@/pages/AssociationsPage';
import { SignInPage } from '@/pages/SignInPage';

const queryClient = new QueryClient({
  defaultOptions: {
    queries: {
      staleTime: 1000 * 60, // 1 minute
      // Execute fetches even when offline so stale PHI counts transition to explicit error/Unavailable state.
      networkMode: 'always',
      // A refusal, incompatible contract, or superseded-session cancellation will not change on retry.
      retry: (failures, error) => {
        if (error instanceof StaleSessionResponseError) {
          return false;
        }
        if (error instanceof ApiRequestError) {
          if (error.code === 'INCOMPATIBLE_CONTRACT' || error.code === 'CONTRACT_VIOLATION') {
            return false;
          }
          if (error.status !== undefined && error.status < 500) {
            return false;
          }
        }
        return failures < 1;
      },
      refetchOnWindowFocus: false,
    },
  },
});

// Unified session reset for manual logout, 401 expiry/revocation, and account replacement.
registerSessionResetHandler(() => {
  void queryClient.cancelQueries();
  queryClient.clear();
});

function RequireSession() {
  const token = useAccessToken();
  const generation = useSessionGeneration();
  return token ? <Outlet key={generation} /> : <Navigate to="/sign-in" replace />;
}

function App() {
  return (
    <QueryClientProvider client={queryClient}>
      <ToastProvider>
        <BrowserRouter>
          <Routes>
            <Route path="/sign-in" element={<SignInPage />} />
            <Route element={<RequireSession />}>
              <Route path="/" element={<Layout />}>
                <Route index element={<DashboardPage />} />
                <Route path="patients" element={<PatientsPage />} />
                <Route path="worklist" element={<WorklistPage />} />
                <Route path="audit" element={<AuditPage />} />
                <Route path="config" element={<ConfigPage />} />
                <Route path="associations" element={<AssociationsPage />} />
              </Route>
            </Route>
          </Routes>
        </BrowserRouter>
      </ToastProvider>
    </QueryClientProvider>
  );
}

export default App;
