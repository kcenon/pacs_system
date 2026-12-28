import axios, {
  type AxiosError,
  type AxiosInstance,
  type AxiosResponse,
  type InternalAxiosRequestConfig,
} from 'axios';
import type {
  ApiError,
  AssociationStatistics,
  ProtectedCapabilities,
  ScopedDashboardCounts,
  ScopedPatient,
  ScopedPatientQuery,
  WorklistItemInput,
  Job,
  JobListResponse,
  JobProgress,
  JobQuery,
  CreateJobRequest,
  MetadataRequest,
  MetadataResponse,
  SortedInstancesResponse,
  SortOrder,
  NavigationInfo,
  WindowLevelPresetsResponse,
  VOILUTInfo,
  FrameInfo,
  Annotation,
  AnnotationCreateRequest,
  AnnotationUpdateRequest,
  AnnotationQuery,
  AnnotationCreateResponse,
  AnnotationUpdateResponse,
  PaginatedResponse,
  Measurement,
  MeasurementCreateRequest,
  MeasurementQuery,
  MeasurementCreateResponse,
  KeyImageCreateRequest,
  KeyImageCreateResponse,
  KeyImageListResponse,
  KeyObjectSelectionDocument,
  ViewerState,
  ViewerStateCreateRequest,
  ViewerStateQuery,
  ViewerStateCreateResponse,
  ViewerStateListResponse,
  RecentStudiesResponse,
} from '../types/api';

import {
  endSession,
  getAccessToken,
  getSessionAbortSignal,
  getSessionGeneration,
  isProtectedPatientReadMode,
  registerSessionResetHandler,
} from '../lib/session';

const API_BASE_URL = '/api/v1';
const API_V2_BASE_URL = '/api/v2';
const EXPECTED_CONTRACT_VERSION = '2.0';
const BLOCKED_PATIENT_KEYS = ['pk', 'other_ids', 'ethnic_group', 'comments'] as const;

interface GenerationTaggedConfig extends InternalAxiosRequestConfig {
  __sessionGeneration?: number;
}

/** Raised when an in-flight request completes after sessionGeneration advanced. */
export class StaleSessionResponseError extends Error {
  constructor(message: string = 'Discarded response from superseded session generation') {
    super(message);
    this.name = 'StaleSessionResponseError';
  }
}

/** A request that failed: status is undefined when no answer came back. */
export class ApiRequestError extends Error {
  readonly status?: number;
  readonly code?: string;

  constructor(message: string, status?: number, code?: string) {
    super(message);
    this.name = 'ApiRequestError';
    this.status = status;
    this.code = code;
  }
}

function asRequestError(error: AxiosError<ApiError>): ApiRequestError {
  const body = error.response?.data?.error;
  return new ApiRequestError(body?.message ?? error.message, error.response?.status, body?.code);
}

function readHeader(response: AxiosResponse, name: string): string | undefined {
  const headers = response.headers as Record<string, unknown> | undefined;
  if (!headers) {
    return undefined;
  }
  const value = headers[name.toLowerCase()];
  if (typeof value === 'string') {
    return value.trim();
  }
  if (Array.isArray(value)) {
    return value.map((item) => String(item).trim()).join(', ');
  }
  return undefined;
}

function assertNoBlockedPatientKeys(record: unknown, contextLabel: string): void {
  if (!record || typeof record !== 'object' || Array.isArray(record)) {
    throw new ApiRequestError(`Invalid ${contextLabel} payload shape`, 502, 'INVALID_PAYLOAD');
  }
  const obj = record as Record<string, unknown>;
  for (const blocked of BLOCKED_PATIENT_KEYS) {
    if (Object.prototype.hasOwnProperty.call(obj, blocked)) {
      throw new ApiRequestError(
        `Blocked field "${blocked}" present in ${contextLabel} response`,
        502,
        'CONTRACT_VIOLATION'
      );
    }
  }
}

class ApiClient {
  private client: AxiosInstance;
  private v2Client: AxiosInstance;
  private requestSeq = 0;
  private capabilitiesByGen: { generation: number; promise: Promise<ProtectedCapabilities> } | null = null;
  private currentSessionReleaseRefs = new Set<string>();
  private priorSessionReleaseRefs = new Set<string>();

  constructor() {
    this.client = axios.create({
      baseURL: API_BASE_URL,
      headers: {
        'Content-Type': 'application/json',
      },
    });

    this.v2Client = axios.create({
      baseURL: API_V2_BASE_URL,
      headers: {
        'Content-Type': 'application/json',
      },
    });

    this.attachSessionInterceptors(this.client);
    this.attachSessionInterceptors(this.v2Client);

    registerSessionResetHandler(() => {
      this.capabilitiesByGen = null;
      this.currentSessionReleaseRefs.forEach((ref) => {
        if (this.priorSessionReleaseRefs.size >= 4096) {
          const oldest = this.priorSessionReleaseRefs.values().next().value;
          if (oldest !== undefined) {
            this.priorSessionReleaseRefs.delete(oldest);
          }
        }
        this.priorSessionReleaseRefs.add(ref);
      });
      this.currentSessionReleaseRefs.clear();
    });
  }

  private attachSessionInterceptors(instance: AxiosInstance) {
    instance.interceptors.request.use((rawConfig) => {
      const config = rawConfig as GenerationTaggedConfig;
      config.__sessionGeneration = getSessionGeneration();
      if (!config.signal) {
        config.signal = getSessionAbortSignal();
      }
      const token = getAccessToken();
      if (token) {
        config.headers.Authorization = `Bearer ${token}`;
      }
      return config;
    });

    instance.interceptors.response.use(
      (response) => {
        const tagged = response.config as GenerationTaggedConfig | undefined;
        if (
          tagged?.__sessionGeneration !== undefined &&
          tagged.__sessionGeneration !== getSessionGeneration()
        ) {
          throw new StaleSessionResponseError();
        }
        return response;
      },
      (error: AxiosError<ApiError>) => {
        const tagged = error.config as GenerationTaggedConfig | undefined;
        const reqGen = tagged?.__sessionGeneration;
        const stale = reqGen !== undefined && reqGen !== getSessionGeneration();
        const cancelled =
          axios.isCancel(error) ||
          error.code === 'ERR_CANCELED' ||
          error.name === 'CanceledError' ||
          error.name === 'AbortError';

        if (stale || cancelled) {
          throw new StaleSessionResponseError();
        }

        // The token expired, was revoked, or was never good: unified teardown returns to sign-in.
        // A 403 keeps the session alive so the page clears only the affected data.
        if (error.response?.status === 401) {
          endSession(reqGen);
        }
        throw asRequestError(error);
      }
    );
  }

  private nextRequestRef(prefix: string): string {
    this.requestSeq += 1;
    return `${prefix}-${getSessionGeneration()}-${this.requestSeq}`;
  }

  private verifyApprovedV2Response(
    response: AxiosResponse,
    expectedRequestRef: string,
    contextLabel: string
  ): void {
    const version = readHeader(response, 'x-pacs-contract-version');
    if (version !== EXPECTED_CONTRACT_VERSION) {
      throw new ApiRequestError(
        `Unexpected contract version on ${contextLabel}`,
        502,
        'INCOMPATIBLE_CONTRACT'
      );
    }

    const cacheControl = (readHeader(response, 'cache-control') ?? '').toLowerCase();
    if (!cacheControl.includes('no-store')) {
      throw new ApiRequestError(
        `Missing Cache-Control: no-store on ${contextLabel}`,
        502,
        'CONTRACT_VIOLATION'
      );
    }

    const echoedRef = readHeader(response, 'x-pacs-request-ref');
    if (!echoedRef || echoedRef !== expectedRequestRef) {
      throw new ApiRequestError(
        `Mismatched X-PACS-Request-Ref on ${contextLabel}`,
        502,
        'CONTRACT_VIOLATION'
      );
    }

    const releaseRef = readHeader(response, 'x-pacs-release-ref');
    if (!releaseRef || releaseRef.includes(',')) {
      throw new ApiRequestError(
        `Missing or duplicated X-PACS-Release-Ref on ${contextLabel}`,
        502,
        'CONTRACT_VIOLATION'
      );
    }
    if (this.priorSessionReleaseRefs.has(releaseRef)) {
      throw new ApiRequestError(
        `Rejected prior-session X-PACS-Release-Ref on ${contextLabel}`,
        502,
        'CONTRACT_VIOLATION'
      );
    }
    this.currentSessionReleaseRefs.add(releaseRef);
  }

  private validateCapabilitiesPayload(
    response: AxiosResponse<ProtectedCapabilities>,
    expectedRequestRef: string
  ): ProtectedCapabilities {
    const version = readHeader(response, 'x-pacs-contract-version');
    const cacheControl = (readHeader(response, 'cache-control') ?? '').toLowerCase();
    const echoedRef = readHeader(response, 'x-pacs-request-ref');
    const data = response.data;
    if (
      version !== EXPECTED_CONTRACT_VERSION ||
      !cacheControl.includes('no-store') ||
      echoedRef !== expectedRequestRef ||
      !data ||
      data.contract_version !== EXPECTED_CONTRACT_VERSION ||
      data.protected_patient_reads !== true ||
      !Array.isArray(data.endpoints)
    ) {
      throw new ApiRequestError(
        'Server does not support the required protected patient read contract (v2.0)',
        502,
        'INCOMPATIBLE_CONTRACT'
      );
    }
    return data;
  }

  /**
   * Mandatory /api/v2/capabilities pre-negotiation before transmitting any
   * protected counts, list filters, or patient detail request (T064).
   * Never falls back to /api/v1/patients*.
   */
  async negotiateProtectedCapabilities(requiredEndpoint?: string): Promise<ProtectedCapabilities> {
    const generation = getSessionGeneration();
    if (!this.capabilitiesByGen || this.capabilitiesByGen.generation !== generation) {
      const requestRef = this.nextRequestRef('req-cap');
      const promise = this.v2Client
        .get<ProtectedCapabilities>('/capabilities', {
          headers: { 'X-PACS-Request-Ref': requestRef },
        })
        .then((response) => this.validateCapabilitiesPayload(response, requestRef))
        .catch((error: unknown) => {
          if (this.capabilitiesByGen?.generation === generation) {
            this.capabilitiesByGen = null;
          }
          if (error instanceof StaleSessionResponseError) {
            throw error;
          }
          if (error instanceof ApiRequestError) {
            if (error.status === 404 || error.status === 405 || error.status === 501) {
              throw new ApiRequestError(
                'Protected patient read contract v2.0 is not supported by this server',
                error.status,
                'INCOMPATIBLE_CONTRACT'
              );
            }
            throw error;
          }
          throw error;
        });
      this.capabilitiesByGen = { generation, promise };
    }

    const caps = await this.capabilitiesByGen.promise;
    if (requiredEndpoint && !caps.endpoints.includes(requiredEndpoint)) {
      throw new ApiRequestError(
        `Server capabilities omit required endpoint ${requiredEndpoint}`,
        502,
        'INCOMPATIBLE_CONTRACT'
      );
    }
    return caps;
  }

  /** Scoped /api/v2/dashboard/counts: fetches zero patient or study rows. */
  async getProtectedDashboardCounts(): Promise<ScopedDashboardCounts> {
    await this.negotiateProtectedCapabilities('/api/v2/dashboard/counts');
    const requestRef = this.nextRequestRef('req-cnt');
    const response = await this.v2Client.get<Record<string, unknown>>('/dashboard/counts', {
      headers: { 'X-PACS-Request-Ref': requestRef },
    });
    this.verifyApprovedV2Response(response, requestRef, 'dashboard counts');
    const data = response.data;
    if (
      !data ||
      typeof data !== 'object' ||
      Array.isArray(data) ||
      typeof data.total_patients !== 'number' ||
      !Number.isFinite(data.total_patients) ||
      typeof data.total_studies !== 'number' ||
      !Number.isFinite(data.total_studies) ||
      Object.prototype.hasOwnProperty.call(data, 'data') ||
      Object.prototype.hasOwnProperty.call(data, 'rows')
    ) {
      throw new ApiRequestError('Invalid dashboard counts response', 502, 'CONTRACT_VIOLATION');
    }
    return {
      total_patients: data.total_patients,
      total_studies: data.total_studies,
    };
  }

  /** Scoped /api/v2/patients list after mandatory capability pre-negotiation. */
  async getProtectedPatients(
    query?: ScopedPatientQuery
  ): Promise<PaginatedResponse<ScopedPatient>> {
    await this.negotiateProtectedCapabilities('/api/v2/patients');
    const requestRef = this.nextRequestRef('req-list');
    const params: Record<string, string | number> = {};
    if (query) {
      for (const [key, value] of Object.entries(query)) {
        if (value !== undefined && value !== '') {
          params[key] = value as string | number;
        }
      }
    }
    const response = await this.v2Client.get<PaginatedResponse<ScopedPatient>>('/patients', {
      params,
      headers: { 'X-PACS-Request-Ref': requestRef },
    });
    this.verifyApprovedV2Response(response, requestRef, 'patient list');
    const payload = response.data;
    if (
      !payload ||
      !Array.isArray(payload.data) ||
      typeof payload.pagination?.total !== 'number' ||
      typeof payload.pagination?.count !== 'number'
    ) {
      throw new ApiRequestError('Invalid patient list response', 502, 'CONTRACT_VIOLATION');
    }
    for (const row of payload.data) {
      assertNoBlockedPatientKeys(row, 'patient list row');
      if (typeof row.patient_ref !== 'string' || row.patient_ref.length === 0) {
        throw new ApiRequestError('Missing session-bound patient_ref in row', 502, 'CONTRACT_VIOLATION');
      }
    }
    return payload;
  }

  /** Separate /api/v2/patients/{patient_ref} detail fetch with strict field validation. */
  async getProtectedPatientDetail(patientRef: string): Promise<ScopedPatient> {
    await this.negotiateProtectedCapabilities('/api/v2/patients/{patient_ref}');
    const requestRef = this.nextRequestRef('req-det');
    const response = await this.v2Client.get<ScopedPatient>(
      `/patients/${encodeURIComponent(patientRef)}`,
      {
        headers: { 'X-PACS-Request-Ref': requestRef },
      }
    );
    this.verifyApprovedV2Response(response, requestRef, 'patient detail');
    assertNoBlockedPatientKeys(response.data, 'patient detail');
    if (typeof response.data.patient_ref !== 'string' || response.data.patient_ref.length === 0) {
      throw new ApiRequestError('Missing session-bound patient_ref in detail', 502, 'CONTRACT_VIOLATION');
    }
    return response.data;
  }

  /** Asks the server about a token before keeping it, so a bad one never becomes a session. */
  async checkAccessToken(token: string) {
    if (isProtectedPatientReadMode()) {
      const requestRef = this.nextRequestRef('req-auth');
      try {
        const response = await axios.get<ProtectedCapabilities>(
          `${API_V2_BASE_URL}/capabilities`,
          {
            headers: {
              Authorization: `Bearer ${token}`,
              'X-PACS-Request-Ref': requestRef,
            },
          }
        );
        this.validateCapabilitiesPayload(response, requestRef);
        return;
      } catch (error) {
        if (error instanceof ApiRequestError) {
          throw error;
        }
        const reqError = asRequestError(error as AxiosError<ApiError>);
        if (reqError.status === 404 || reqError.status === 405 || reqError.status === 501) {
          throw new ApiRequestError(
            'Protected patient read contract v2.0 is not supported by this server',
            reqError.status,
            'INCOMPATIBLE_CONTRACT'
          );
        }
        throw reqError;
      }
    }

    try {
      await axios.get(`${API_BASE_URL}/system/status`, {
        headers: { Authorization: `Bearer ${token}` },
      });
    } catch (error) {
      throw asRequestError(error as AxiosError<ApiError>);
    }
  }

  // System endpoints
  async getSystemStatus() {
    const response = await this.client.get('/system/status');
    return response.data;
  }

  async getSystemMetrics() {
    const response = await this.client.get('/system/metrics');
    return response.data;
  }

  async getSystemConfig() {
    const response = await this.client.get('/system/config');
    return response.data;
  }

  async getSystemVersion() {
    const response = await this.client.get('/system/version');
    return response.data;
  }

  // Patient endpoints
  async getPatients(params?: Record<string, string | number | undefined>) {
    const response = await this.client.get('/patients', { params });
    return response.data;
  }

  async getPatient(patientId: string) {
    const response = await this.client.get(`/patients/${encodeURIComponent(patientId)}`);
    return response.data;
  }

  async getPatientStudies(patientId: string) {
    const response = await this.client.get(`/patients/${encodeURIComponent(patientId)}/studies`);
    return response.data;
  }

  // Study endpoints
  async getStudies(params?: Record<string, string | number>) {
    const response = await this.client.get('/studies', { params });
    return response.data;
  }

  async getStudy(studyUid: string) {
    const response = await this.client.get(`/studies/${encodeURIComponent(studyUid)}`);
    return response.data;
  }

  async getStudySeries(studyUid: string) {
    const response = await this.client.get(`/studies/${encodeURIComponent(studyUid)}/series`);
    return response.data;
  }

  // Series endpoints
  async getSeries(seriesUid: string) {
    const response = await this.client.get(`/series/${encodeURIComponent(seriesUid)}`);
    return response.data;
  }

  async getSeriesInstances(seriesUid: string) {
    const response = await this.client.get(`/series/${encodeURIComponent(seriesUid)}/instances`);
    return response.data;
  }

  // Worklist endpoints
  async getWorklist(params?: Record<string, string | number | boolean | undefined>) {
    const response = await this.client.get('/worklist', { params });
    return response.data;
  }

  async getWorklistItem(itemId: number) {
    const response = await this.client.get(`/worklist/${itemId}`);
    return response.data;
  }

  async createWorklistItem(item: WorklistItemInput) {
    const response = await this.client.post('/worklist', item);
    return response.data;
  }

  async updateWorklistItem(itemId: number, item: { step_status: string }) {
    const response = await this.client.put(`/worklist/${itemId}`, item);
    return response.data;
  }

  async deleteWorklistItem(itemId: number) {
    const response = await this.client.delete(`/worklist/${itemId}`);
    return response.data;
  }

  // Audit endpoints
  async getAuditLogs(params?: Record<string, string | number | undefined>) {
    const response = await this.client.get('/audit/logs', { params });
    return response.data;
  }

  async getAuditLog(pk: number) {
    const response = await this.client.get(`/audit/logs/${pk}`);
    return response.data;
  }

  async exportAuditLogs(params?: Record<string, string | undefined>, format: 'json' | 'csv' = 'json') {
    const response = await this.client.get('/audit/export', {
      params: { ...params, format },
      responseType: format === 'csv' ? 'blob' : 'json',
    });
    return response.data;
  }

  // Association endpoints
  async getAssociations(): Promise<AssociationStatistics> {
    const response = await this.client.get('/associations/active');
    return response.data;
  }

  async getAssociation(id: string) {
    const response = await this.client.get(`/associations/${id}`);
    return response.data;
  }

  // Legacy dashboard counts kept separate from associations; never fabricates 0 when missing.
  async getLegacyDashboardCounts(): Promise<ScopedDashboardCounts> {
    const [patients, studies] = await Promise.all([
      this.getPatients({ limit: 1 }),
      this.getStudies({ limit: 1 }),
    ]);

    const totalPatients = patients?.pagination?.total;
    const totalStudies = studies?.pagination?.total;
    if (typeof totalPatients !== 'number' || typeof totalStudies !== 'number') {
      throw new ApiRequestError('Dashboard counts unavailable from server response', 502, 'INVALID_PAYLOAD');
    }

    return {
      total_patients: totalPatients,
      total_studies: totalStudies,
    };
  }

  // Dashboard aggregated stats (legacy helper retained for API compatibility)
  async getDashboardStats() {
    const [associations, counts] = await Promise.all([
      this.getAssociations(),
      isProtectedPatientReadMode()
        ? this.getProtectedDashboardCounts()
        : this.getLegacyDashboardCounts(),
    ]);

    return {
      active_associations: associations.active_count,
      total_patients: counts.total_patients,
      total_studies: counts.total_studies,
    };
  }

  // Recent activity (latest audit logs)
  async getRecentActivity(limit: number = 10) {
    const response = await this.client.get('/audit/logs', {
      params: { limit, offset: 0 },
    });
    return response.data;
  }

  // Job endpoints
  async getJobs(params?: JobQuery): Promise<JobListResponse> {
    const response = await this.client.get('/jobs', { params });
    return response.data;
  }

  async getJob(jobId: string): Promise<Job> {
    const response = await this.client.get(`/jobs/${encodeURIComponent(jobId)}`);
    return response.data;
  }

  async createJob(job: CreateJobRequest): Promise<Job> {
    const response = await this.client.post('/jobs', job);
    return response.data;
  }

  async deleteJob(jobId: string): Promise<void> {
    await this.client.delete(`/jobs/${encodeURIComponent(jobId)}`);
  }

  async getJobProgress(jobId: string): Promise<JobProgress> {
    const response = await this.client.get(`/jobs/${encodeURIComponent(jobId)}/progress`);
    return response.data;
  }

  async startJob(jobId: string): Promise<Job> {
    const response = await this.client.post(`/jobs/${encodeURIComponent(jobId)}/start`);
    return response.data;
  }

  async pauseJob(jobId: string): Promise<Job> {
    const response = await this.client.post(`/jobs/${encodeURIComponent(jobId)}/pause`);
    return response.data;
  }

  async resumeJob(jobId: string): Promise<Job> {
    const response = await this.client.post(`/jobs/${encodeURIComponent(jobId)}/resume`);
    return response.data;
  }

  async cancelJob(jobId: string): Promise<Job> {
    const response = await this.client.post(`/jobs/${encodeURIComponent(jobId)}/cancel`);
    return response.data;
  }

  async retryJob(jobId: string): Promise<Job> {
    const response = await this.client.post(`/jobs/${encodeURIComponent(jobId)}/retry`);
    return response.data;
  }

  // Metadata endpoints (Issue #544)
  async getInstanceMetadata(
    sopInstanceUid: string,
    request?: MetadataRequest
  ): Promise<MetadataResponse> {
    const params: Record<string, string> = {};
    if (request?.tags?.length) {
      params.tags = request.tags.join(',');
    }
    if (request?.preset) {
      params.preset = request.preset;
    }
    if (request?.include_private) {
      params.include_private = 'true';
    }
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/metadata`,
      { params }
    );
    return response.data;
  }

  async getSortedInstances(
    seriesUid: string,
    sortBy: SortOrder = 'position',
    direction: 'asc' | 'desc' = 'asc'
  ): Promise<SortedInstancesResponse> {
    const response = await this.client.get(
      `/series/${encodeURIComponent(seriesUid)}/instances/sorted`,
      { params: { sort_by: sortBy, direction } }
    );
    return response.data;
  }

  async getInstanceNavigation(sopInstanceUid: string): Promise<NavigationInfo> {
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/navigation`
    );
    return response.data;
  }

  async getWindowLevelPresets(modality?: string): Promise<WindowLevelPresetsResponse> {
    const params: Record<string, string> = {};
    if (modality) {
      params.modality = modality;
    }
    const response = await this.client.get('/presets/window-level', { params });
    return response.data;
  }

  async getInstanceVOILUT(sopInstanceUid: string): Promise<VOILUTInfo> {
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/voi-lut`
    );
    return response.data;
  }

  async getInstanceFrameInfo(sopInstanceUid: string): Promise<FrameInfo> {
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/frame-info`
    );
    return response.data;
  }

  // Annotation endpoints (Issue #545, #584)
  async createAnnotation(
    request: AnnotationCreateRequest
  ): Promise<AnnotationCreateResponse> {
    const response = await this.client.post('/annotations', request);
    return response.data;
  }

  async getAnnotations(
    query?: AnnotationQuery
  ): Promise<PaginatedResponse<Annotation>> {
    const response = await this.client.get('/annotations', { params: query });
    return response.data;
  }

  async getAnnotation(annotationId: string): Promise<Annotation> {
    const response = await this.client.get(
      `/annotations/${encodeURIComponent(annotationId)}`
    );
    return response.data;
  }

  async updateAnnotation(
    annotationId: string,
    request: AnnotationUpdateRequest
  ): Promise<AnnotationUpdateResponse> {
    const response = await this.client.put(
      `/annotations/${encodeURIComponent(annotationId)}`,
      request
    );
    return response.data;
  }

  async deleteAnnotation(annotationId: string): Promise<void> {
    await this.client.delete(
      `/annotations/${encodeURIComponent(annotationId)}`
    );
  }

  async getInstanceAnnotations(
    sopInstanceUid: string
  ): Promise<{ data: Annotation[] }> {
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/annotations`
    );
    return response.data;
  }

  // Measurement endpoints (Issue #545, #584)
  async createMeasurement(
    request: MeasurementCreateRequest
  ): Promise<MeasurementCreateResponse> {
    const response = await this.client.post('/measurements', request);
    return response.data;
  }

  async getMeasurements(
    query?: MeasurementQuery
  ): Promise<PaginatedResponse<Measurement>> {
    const response = await this.client.get('/measurements', { params: query });
    return response.data;
  }

  async getMeasurement(measurementId: string): Promise<Measurement> {
    const response = await this.client.get(
      `/measurements/${encodeURIComponent(measurementId)}`
    );
    return response.data;
  }

  async deleteMeasurement(measurementId: string): Promise<void> {
    await this.client.delete(
      `/measurements/${encodeURIComponent(measurementId)}`
    );
  }

  async getInstanceMeasurements(
    sopInstanceUid: string
  ): Promise<{ data: Measurement[] }> {
    const response = await this.client.get(
      `/instances/${encodeURIComponent(sopInstanceUid)}/measurements`
    );
    return response.data;
  }

  // Key Image endpoints (Issue #545, #584)
  async createKeyImage(
    studyUid: string,
    request: KeyImageCreateRequest
  ): Promise<KeyImageCreateResponse> {
    const response = await this.client.post(
      `/studies/${encodeURIComponent(studyUid)}/key-images`,
      request
    );
    return response.data;
  }

  async getStudyKeyImages(studyUid: string): Promise<KeyImageListResponse> {
    const response = await this.client.get(
      `/studies/${encodeURIComponent(studyUid)}/key-images`
    );
    return response.data;
  }

  async deleteKeyImage(keyImageId: string): Promise<void> {
    await this.client.delete(
      `/key-images/${encodeURIComponent(keyImageId)}`
    );
  }

  async exportKeyImagesAsSR(
    studyUid: string
  ): Promise<KeyObjectSelectionDocument> {
    const response = await this.client.post(
      `/studies/${encodeURIComponent(studyUid)}/key-images/export-sr`
    );
    return response.data;
  }

  // Viewer State endpoints (Issue #545, #584)
  async createViewerState(
    request: ViewerStateCreateRequest
  ): Promise<ViewerStateCreateResponse> {
    const response = await this.client.post('/viewer-states', request);
    return response.data;
  }

  async getViewerStates(
    query?: ViewerStateQuery
  ): Promise<ViewerStateListResponse> {
    const response = await this.client.get('/viewer-states', { params: query });
    return response.data;
  }

  async getViewerState(stateId: string): Promise<ViewerState> {
    const response = await this.client.get(
      `/viewer-states/${encodeURIComponent(stateId)}`
    );
    return response.data;
  }

  async deleteViewerState(stateId: string): Promise<void> {
    await this.client.delete(
      `/viewer-states/${encodeURIComponent(stateId)}`
    );
  }

  // Recent Studies endpoints (Issue #545, #584)
  async getUserRecentStudies(
    userId: string,
    limit?: number
  ): Promise<RecentStudiesResponse> {
    const params: Record<string, number> = {};
    if (limit !== undefined) {
      params.limit = limit;
    }
    const response = await this.client.get(
      `/users/${encodeURIComponent(userId)}/recent-studies`,
      { params }
    );
    return response.data;
  }
}

export const apiClient = new ApiClient();
