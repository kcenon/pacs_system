import { useState, useCallback, useMemo, useEffect, type KeyboardEvent } from 'react';
import { useQuery } from '@tanstack/react-query';
import {
  Search,
  ChevronRight,
  ChevronDown,
  User,
  Calendar,
  Filter,
  FileImage,
  Layers,
  X,
  Info,
  Folder,
  FolderOpen,
  File,
  ShieldAlert,
} from 'lucide-react';
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card';
import { Input } from '@/components/ui/input';
import { Button } from '@/components/ui/button';
import { Badge } from '@/components/ui/badge';
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table';
import { ApiErrorNotice } from '@/components/ui/api-error';
import { apiClient } from '@/api/client';
import {
  getPatientPageSize,
  isProtectedPatientReadMode,
  useSessionGeneration,
} from '@/lib/session';
import { formatDate, formatTime, formatBytes, cn } from '@/lib/utils';
import type {
  Patient,
  ScopedPatient,
  ScopedPatientSortOrder,
  Study,
  Series,
  Instance,
  PaginatedResponse,
} from '@/types/api';

// Debounce hook for search input
function useDebounce<T>(value: T, delay: number): T {
  const [debouncedValue, setDebouncedValue] = useState<T>(value);

  useEffect(() => {
    const handler = setTimeout(() => {
      setDebouncedValue(value);
    }, delay);

    return () => {
      clearTimeout(handler);
    };
  }, [value, delay]);

  return debouncedValue;
}

function hasOwnField(record: object, field: string): boolean {
  return Object.prototype.hasOwnProperty.call(record, field);
}

// ============================================================================
// Protected /api/v2 Patient Detail & List Views (W06 + W12)
// ============================================================================

function ScopedPatientDetailPanel({
  patientRef,
  onClose,
}: {
  patientRef: string;
  onClose: () => void;
}) {
  const sessionGeneration = useSessionGeneration();

  const {
    data: detail,
    isLoading,
    error,
  } = useQuery<ScopedPatient>({
    queryKey: ['protected-patient-detail', sessionGeneration, patientRef],
    queryFn: () => apiClient.getProtectedPatientDetail(patientRef),
    retry: false,
    gcTime: 0,
  });

  const authorizedEntries = useMemo(() => {
    if (!detail) {
      return [] as Array<{ key: string; label: string; value: string }>;
    }
    const entries: Array<{ key: string; label: string; value: string }> = [];
    if (hasOwnField(detail, 'patient_id') && detail.patient_id !== undefined) {
      entries.push({ key: 'patient_id', label: 'Patient ID', value: detail.patient_id });
    }
    if (hasOwnField(detail, 'patient_name') && detail.patient_name !== undefined) {
      entries.push({ key: 'patient_name', label: 'Patient Name', value: detail.patient_name });
    }
    if (hasOwnField(detail, 'birth_date') && detail.birth_date !== undefined) {
      entries.push({
        key: 'birth_date',
        label: 'Birth Date',
        value: formatDate(detail.birth_date),
      });
    }
    if (hasOwnField(detail, 'sex') && detail.sex !== undefined) {
      entries.push({ key: 'sex', label: 'Sex', value: detail.sex });
    }
    return entries;
  }, [detail]);

  return (
    <div className="space-y-4" data-testid="scoped-patient-detail">
      <Card>
        <CardHeader className="flex flex-row items-start justify-between py-3">
          <div>
            <CardTitle className="flex items-center text-xl">
              <User className="mr-2 h-5 w-5" />
              {isLoading
                ? 'Loading Patient Details'
                : error || !detail
                  ? 'Patient Details Unavailable'
                  : hasOwnField(detail, 'patient_name') && detail.patient_name
                    ? detail.patient_name
                    : detail.patient_id ?? 'Authorized Patient Record'}
            </CardTitle>
            <CardDescription className="mt-1">
              Reauthorized detail view fetched separately via session-bound reference
            </CardDescription>
          </div>
          <Button variant="outline" onClick={onClose}>
            Back to Patient List
          </Button>
        </CardHeader>
        <CardContent>
          {isLoading ? (
            <div className="py-8 text-center text-muted-foreground">
              Loading patient details...
            </div>
          ) : error || !detail ? (
            <ApiErrorNotice error={error} what="patient details" />
          ) : (
            <dl className="grid gap-3 sm:grid-cols-2" data-testid="authorized-detail-fields">
              {authorizedEntries.map((entry) => (
                <div
                  key={entry.key}
                  className="rounded-md border p-3"
                  data-field={entry.key}
                >
                  <dt className="text-xs font-medium uppercase tracking-wide text-muted-foreground">
                    {entry.label}
                  </dt>
                  <dd className="mt-1 text-sm font-semibold">{entry.value}</dd>
                </div>
              ))}
            </dl>
          )}
        </CardContent>
      </Card>

      <Card>
        <CardHeader className="py-3">
          <CardTitle className="flex items-center gap-2 text-base">
            <ShieldAlert className="h-4 w-4 text-muted-foreground" />
            Studies and Series Access
          </CardTitle>
          <CardDescription>
            Study and series drill-down endpoints remain closed in protected patient-read mode until
            separately authorized.
          </CardDescription>
        </CardHeader>
      </Card>
    </div>
  );
}

type ProtectedFilterField = 'patient_name' | 'patient_id';

function ProtectedPatientsView() {
  const sessionGeneration = useSessionGeneration();
  const pageSize = getPatientPageSize();
  const [search, setSearch] = useState('');
  const [filterField, setFilterField] = useState<ProtectedFilterField>('patient_name');
  const [sortBy, setSortBy] = useState<ScopedPatientSortOrder>('patient_id_asc');
  const [selectedPatientRef, setSelectedPatientRef] = useState<string | null>(null);
  const [page, setPage] = useState(0);

  const debouncedSearch = useDebounce(search, 250);

  const queryParams = useMemo(() => {
    const trimmed = debouncedSearch.trim();
    return {
      patient_name:
        filterField === 'patient_name' && trimmed
          ? `${trimmed.replace(/\*+$/, '')}*`
          : undefined,
      patient_id: filterField === 'patient_id' && trimmed ? trimmed : undefined,
      sort_by: sortBy,
      limit: pageSize,
      offset: page * pageSize,
    };
  }, [debouncedSearch, filterField, sortBy, page, pageSize]);

  const { data, isLoading, error } = useQuery<PaginatedResponse<ScopedPatient>>({
    queryKey: [
      'protected-patients',
      sessionGeneration,
      filterField,
      debouncedSearch,
      sortBy,
      page,
      pageSize,
    ],
    queryFn: () => apiClient.getProtectedPatients(queryParams),
    gcTime: 0,
  });

  // On any error (including 403), show zero list rows so affected data is immediately removed.
  const patients = error ? [] : data?.data ?? [];
  const total = error ? 0 : data?.pagination?.total ?? 0;
  const totalPages = Math.ceil(total / pageSize);

  const handleRowKeyDown = (event: KeyboardEvent<HTMLTableRowElement>, patientRef: string) => {
    if (event.key === 'Enter' || event.key === ' ') {
      event.preventDefault();
      setSelectedPatientRef(patientRef);
    }
  };

  if (selectedPatientRef) {
    return (
      <div className="space-y-6">
        <ScopedPatientDetailPanel
          patientRef={selectedPatientRef}
          onClose={() => setSelectedPatientRef(null)}
        />
      </div>
    );
  }

  return (
    <div className="space-y-6">
      <div>
        <h2 className="text-3xl font-bold tracking-tight">Patients</h2>
        <p className="text-muted-foreground">
          Browse and search authorized patient records through protected /api/v2 reads
        </p>
      </div>

      <Card>
        <CardHeader>
          <CardTitle>Patient List</CardTitle>
          <CardDescription>
            {error ? 'Patient list unavailable' : `Total: ${total} patients`}
          </CardDescription>
        </CardHeader>
        <CardContent>
          <div className="mb-4 flex flex-wrap items-center gap-2">
            <select
              aria-label="Search field"
              className="h-10 rounded-md border border-input bg-background px-3 text-sm"
              value={filterField}
              onChange={(e) => {
                setFilterField(e.target.value as ProtectedFilterField);
                setPage(0);
              }}
            >
              <option value="patient_name">Patient Name</option>
              <option value="patient_id">Patient ID</option>
            </select>
            <div className="relative flex-1 min-w-[200px]">
              <Search className="absolute left-2.5 top-2.5 h-4 w-4 text-muted-foreground" />
              <Input
                aria-label="Search patients"
                placeholder={
                  filterField === 'patient_name'
                    ? 'Search by patient name...'
                    : 'Search by patient ID...'
                }
                value={search}
                onChange={(e) => {
                  setSearch(e.target.value);
                  setPage(0);
                }}
                className="pl-8"
              />
            </div>
            <select
              aria-label="Sort patients"
              className="h-10 rounded-md border border-input bg-background px-3 text-sm"
              value={sortBy}
              onChange={(e) => {
                setSortBy(e.target.value as ScopedPatientSortOrder);
                setPage(0);
              }}
            >
              <option value="patient_id_asc">Sort: Patient ID</option>
              <option value="patient_name_asc">Sort: Patient Name</option>
            </select>
          </div>

          {isLoading ? (
            <div className="py-8 text-center text-muted-foreground">Loading patients...</div>
          ) : error ? (
            <ApiErrorNotice error={error} what="patients" />
          ) : patients.length === 0 ? (
            <div className="py-8 text-center text-muted-foreground">No patients found.</div>
          ) : (
            <>
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>Patient ID</TableHead>
                    <TableHead>Name</TableHead>
                    <TableHead>Birth Date</TableHead>
                    <TableHead>Sex</TableHead>
                    <TableHead>Action</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {patients.map((patient) => {
                    const hasName = hasOwnField(patient, 'patient_name');
                    const hasBirthDate = hasOwnField(patient, 'birth_date');
                    const hasSex = hasOwnField(patient, 'sex');
                    const label = patient.patient_id ?? patient.patient_ref;
                    return (
                      <TableRow
                        key={patient.patient_ref}
                        tabIndex={0}
                        aria-label={`View patient ${label}`}
                        className="cursor-pointer focus:outline-none focus:ring-2 focus:ring-ring"
                        onClick={() => setSelectedPatientRef(patient.patient_ref)}
                        onKeyDown={(event) => handleRowKeyDown(event, patient.patient_ref)}
                      >
                        <TableCell className="font-medium">
                          {patient.patient_id ?? '—'}
                        </TableCell>
                        <TableCell data-omitted={hasName ? undefined : 'true'}>
                          {hasName ? patient.patient_name : 'Not disclosed'}
                        </TableCell>
                        <TableCell data-omitted={hasBirthDate ? undefined : 'true'}>
                          {hasBirthDate && patient.birth_date
                            ? formatDate(patient.birth_date)
                            : '—'}
                        </TableCell>
                        <TableCell data-omitted={hasSex ? undefined : 'true'}>
                          {hasSex ? patient.sex : '—'}
                        </TableCell>
                        <TableCell>
                          <ChevronRight className="h-4 w-4 text-muted-foreground" />
                        </TableCell>
                      </TableRow>
                    );
                  })}
                </TableBody>
              </Table>

              {totalPages > 1 && (
                <div className="mt-4 flex items-center justify-between">
                  <div className="text-sm text-muted-foreground">
                    Page {page + 1} of {totalPages}
                  </div>
                  <div className="space-x-2">
                    <Button
                      variant="outline"
                      size="sm"
                      onClick={() => setPage((p) => Math.max(0, p - 1))}
                      disabled={page === 0}
                    >
                      Previous
                    </Button>
                    <Button
                      variant="outline"
                      size="sm"
                      onClick={() => setPage((p) => Math.min(totalPages - 1, p + 1))}
                      disabled={page >= totalPages - 1}
                    >
                      Next
                    </Button>
                  </div>
                </div>
              )}
            </>
          )}
        </CardContent>
      </Card>
    </div>
  );
}

// ============================================================================
// Legacy /api/v1 Patient Browser (Retained for opt-out backward compatibility)
// ============================================================================

interface StudyFilters {
  dateFrom: string;
  dateTo: string;
  modality: string;
}

interface TreeNodeProps {
  label: string;
  icon: React.ReactNode;
  expandedIcon?: React.ReactNode;
  isExpanded?: boolean;
  isSelected?: boolean;
  hasChildren?: boolean;
  level?: number;
  onClick?: () => void;
  onExpand?: () => void;
  badge?: string;
}

function TreeNode({
  label,
  icon,
  expandedIcon,
  isExpanded = false,
  isSelected = false,
  hasChildren = false,
  level = 0,
  onClick,
  onExpand,
  badge,
}: TreeNodeProps) {
  return (
    <div
      className={cn(
        'flex items-center gap-2 py-1.5 px-2 rounded cursor-pointer hover:bg-muted/50 transition-colors',
        isSelected && 'bg-muted'
      )}
      style={{ paddingLeft: `${level * 16 + 8}px` }}
      onClick={onClick}
    >
      {hasChildren ? (
        <button
          className="p-0.5 hover:bg-muted rounded"
          onClick={(e) => {
            e.stopPropagation();
            onExpand?.();
          }}
        >
          {isExpanded ? (
            <ChevronDown className="h-4 w-4 text-muted-foreground" />
          ) : (
            <ChevronRight className="h-4 w-4 text-muted-foreground" />
          )}
        </button>
      ) : (
        <span className="w-5" />
      )}
      {isExpanded && expandedIcon ? expandedIcon : icon}
      <span className="flex-1 truncate text-sm">{label}</span>
      {badge && (
        <Badge variant="secondary" className="ml-auto text-xs">
          {badge}
        </Badge>
      )}
    </div>
  );
}

interface MetadataViewerProps {
  title: string;
  data: Record<string, string | number | null | undefined>;
  onClose?: () => void;
}

function MetadataViewer({ title, data, onClose }: MetadataViewerProps) {
  return (
    <Card className="h-full">
      <CardHeader className="flex flex-row items-center justify-between py-3">
        <CardTitle className="text-lg flex items-center gap-2">
          <Info className="h-4 w-4" />
          {title}
        </CardTitle>
        {onClose && (
          <Button variant="ghost" size="sm" onClick={onClose}>
            <X className="h-4 w-4" />
          </Button>
        )}
      </CardHeader>
      <CardContent className="space-y-2 max-h-[400px] overflow-y-auto">
        {Object.entries(data).map(([key, value]) => (
          <div key={key} className="flex justify-between text-sm border-b pb-1">
            <span className="text-muted-foreground capitalize">
              {key.replace(/_/g, ' ')}
            </span>
            <span className="font-medium truncate ml-2 max-w-[200px]" title={String(value ?? '-')}>
              {value ?? '-'}
            </span>
          </div>
        ))}
      </CardContent>
    </Card>
  );
}

interface StudyFiltersProps {
  filters: StudyFilters;
  onFiltersChange: (filters: StudyFilters) => void;
  onClear: () => void;
  availableModalities: string[];
}

function StudyFiltersPanel({
  filters,
  onFiltersChange,
  onClear,
  availableModalities,
}: StudyFiltersProps) {
  const hasFilters = filters.dateFrom || filters.dateTo || filters.modality;

  return (
    <div className="flex flex-wrap items-center gap-3 p-3 bg-muted/30 rounded-lg">
      <Filter className="h-4 w-4 text-muted-foreground" />
      <div className="flex items-center gap-2">
        <label className="text-sm text-muted-foreground">Date:</label>
        <Input
          type="date"
          className="h-8 w-36"
          value={filters.dateFrom}
          onChange={(e) => onFiltersChange({ ...filters, dateFrom: e.target.value })}
          placeholder="From"
        />
        <span className="text-muted-foreground">-</span>
        <Input
          type="date"
          className="h-8 w-36"
          value={filters.dateTo}
          onChange={(e) => onFiltersChange({ ...filters, dateTo: e.target.value })}
          placeholder="To"
        />
      </div>
      <div className="flex items-center gap-2">
        <label className="text-sm text-muted-foreground">Modality:</label>
        <select
          className="h-8 px-3 rounded-md border border-input bg-background text-sm"
          value={filters.modality}
          onChange={(e) => onFiltersChange({ ...filters, modality: e.target.value })}
        >
          <option value="">All</option>
          {availableModalities.map((mod) => (
            <option key={mod} value={mod}>
              {mod}
            </option>
          ))}
        </select>
      </div>
      {hasFilters && (
        <Button variant="ghost" size="sm" onClick={onClear}>
          Clear filters
        </Button>
      )}
    </div>
  );
}

function PatientBrowser({
  patient,
  onClose,
}: {
  patient: Patient;
  onClose: () => void;
}) {
  const sessionGeneration = useSessionGeneration();
  const [selectedStudy, setSelectedStudy] = useState<Study | null>(null);
  const [selectedSeries, setSelectedSeries] = useState<Series | null>(null);
  const [selectedInstance, setSelectedInstance] = useState<Instance | null>(null);
  const [expandedStudies, setExpandedStudies] = useState<Set<string>>(new Set());
  const [expandedSeries, setExpandedSeries] = useState<Set<string>>(new Set());
  const [studyFilters, setStudyFilters] = useState<StudyFilters>({
    dateFrom: '',
    dateTo: '',
    modality: '',
  });

  const { data: studiesData, isLoading: studiesLoading, error: studiesError } = useQuery({
    queryKey: ['patient-studies', sessionGeneration, patient.patient_id],
    queryFn: () => apiClient.getPatientStudies(patient.patient_id),
  });

  const studies: Study[] = useMemo(() => studiesData?.data || [], [studiesData]);

  const availableModalities = useMemo(() => {
    const modalities = new Set<string>();
    studies.forEach((study) => {
      if (study.modalities_in_study) {
        study.modalities_in_study.split('\\').forEach((m) => modalities.add(m.trim()));
      }
    });
    return Array.from(modalities).sort();
  }, [studies]);

  const filteredStudies = useMemo(() => {
    return studies.filter((study) => {
      if (studyFilters.dateFrom) {
        const studyDate = formatDate(study.study_date);
        if (studyDate < studyFilters.dateFrom) return false;
      }
      if (studyFilters.dateTo) {
        const studyDate = formatDate(study.study_date);
        if (studyDate > studyFilters.dateTo) return false;
      }
      if (studyFilters.modality && study.modalities_in_study) {
        if (!study.modalities_in_study.includes(studyFilters.modality)) return false;
      }
      return true;
    });
  }, [studies, studyFilters]);

  const { data: seriesData, error: seriesError } = useQuery({
    queryKey: ['study-series', sessionGeneration, selectedStudy?.study_instance_uid],
    queryFn: () =>
      selectedStudy ? apiClient.getStudySeries(selectedStudy.study_instance_uid) : null,
    enabled: !!selectedStudy,
  });

  const seriesList: Series[] = seriesData?.data || [];

  const { data: instancesData, error: instancesError } = useQuery({
    queryKey: ['series-instances', sessionGeneration, selectedSeries?.series_instance_uid],
    queryFn: () =>
      selectedSeries
        ? apiClient.getSeriesInstances(selectedSeries.series_instance_uid)
        : null,
    enabled: !!selectedSeries,
  });

  const instances: Instance[] = instancesData?.data || [];

  const toggleStudyExpanded = useCallback((studyUid: string) => {
    setExpandedStudies((prev) => {
      const next = new Set(prev);
      if (next.has(studyUid)) {
        next.delete(studyUid);
      } else {
        next.add(studyUid);
      }
      return next;
    });
  }, []);

  const toggleSeriesExpanded = useCallback((seriesUid: string) => {
    setExpandedSeries((prev) => {
      const next = new Set(prev);
      if (next.has(seriesUid)) {
        next.delete(seriesUid);
      } else {
        next.add(seriesUid);
      }
      return next;
    });
  }, []);

  const handleStudySelect = useCallback((study: Study) => {
    setSelectedStudy(study);
    setSelectedSeries(null);
    setSelectedInstance(null);
    setExpandedStudies((prev) => new Set(prev).add(study.study_instance_uid));
  }, []);

  const handleSeriesSelect = useCallback((series: Series) => {
    setSelectedSeries(series);
    setSelectedInstance(null);
    setExpandedSeries((prev) => new Set(prev).add(series.series_instance_uid));
  }, []);

  const handleInstanceSelect = useCallback((instance: Instance) => {
    setSelectedInstance(instance);
  }, []);

  const clearFilters = useCallback(() => {
    setStudyFilters({ dateFrom: '', dateTo: '', modality: '' });
  }, []);

  const selectedMetadata = useMemo(() => {
    if (selectedInstance) {
      return {
        title: 'Instance Details',
        data: {
          'SOP Instance UID': selectedInstance.sop_instance_uid,
          'SOP Class UID': selectedInstance.sop_class_uid,
          'Transfer Syntax': selectedInstance.transfer_syntax,
          'Instance Number': selectedInstance.instance_number,
          'File Size': formatBytes(selectedInstance.file_size),
        },
      };
    }
    if (selectedSeries) {
      return {
        title: 'Series Details',
        data: {
          'Series Instance UID': selectedSeries.series_instance_uid,
          'Series Number': selectedSeries.series_number,
          Modality: selectedSeries.modality,
          Description: selectedSeries.series_description,
          'Body Part': selectedSeries.body_part_examined,
          'Station Name': selectedSeries.station_name,
          'Number of Instances': selectedSeries.num_instances,
        },
      };
    }
    if (selectedStudy) {
      return {
        title: 'Study Details',
        data: {
          'Study Instance UID': selectedStudy.study_instance_uid,
          'Study ID': selectedStudy.study_id,
          'Study Date': formatDate(selectedStudy.study_date),
          'Study Time': formatTime(selectedStudy.study_time),
          'Accession Number': selectedStudy.accession_number,
          'Referring Physician': selectedStudy.referring_physician,
          Description: selectedStudy.study_description,
          Modalities: selectedStudy.modalities_in_study,
          'Number of Series': selectedStudy.num_series,
          'Number of Instances': selectedStudy.num_instances,
        },
      };
    }
    return null;
  }, [selectedStudy, selectedSeries, selectedInstance]);

  return (
    <div className="space-y-4">
      <Card>
        <CardHeader className="flex flex-row items-start justify-between py-3">
          <div>
            <CardTitle className="flex items-center text-xl">
              <User className="mr-2 h-5 w-5" />
              {patient.patient_name || 'Unknown'}
            </CardTitle>
            <CardDescription className="mt-1">
              Patient ID: {patient.patient_id} | Birth Date: {formatDate(patient.birth_date)} |
              Sex: {patient.sex || '-'}
            </CardDescription>
          </div>
          <Button variant="outline" onClick={onClose}>
            Back to Patient List
          </Button>
        </CardHeader>
      </Card>

      <StudyFiltersPanel
        filters={studyFilters}
        onFiltersChange={setStudyFilters}
        onClear={clearFilters}
        availableModalities={availableModalities}
      />

      <div className="grid gap-4 lg:grid-cols-3">
        <Card className="lg:col-span-2">
          <CardHeader className="py-3">
            <CardTitle className="text-lg flex items-center gap-2">
              <Layers className="h-4 w-4" />
              Studies / Series / Instances
            </CardTitle>
            <CardDescription>
              {filteredStudies.length} studies | Click to expand and view details
            </CardDescription>
          </CardHeader>
          <CardContent className="max-h-[500px] overflow-y-auto">
            {seriesError && <ApiErrorNotice error={seriesError} what="the series" />}
            {instancesError && <ApiErrorNotice error={instancesError} what="the instances" />}
            {studiesLoading ? (
              <div className="py-8 text-center text-muted-foreground">Loading studies...</div>
            ) : studiesError ? (
              <ApiErrorNotice error={studiesError} what="the studies" />
            ) : filteredStudies.length === 0 ? (
              <div className="py-8 text-center text-muted-foreground">
                No studies found for this patient.
              </div>
            ) : (
              <div className="space-y-1">
                {filteredStudies.map((study) => {
                  const isStudyExpanded = expandedStudies.has(study.study_instance_uid);
                  const isStudySelected =
                    selectedStudy?.study_instance_uid === study.study_instance_uid &&
                    !selectedSeries;

                  return (
                    <div key={study.pk}>
                      <TreeNode
                        label={`${formatDate(study.study_date)} - ${study.study_description || 'No description'}`}
                        icon={<Folder className="h-4 w-4 text-blue-500" />}
                        expandedIcon={<FolderOpen className="h-4 w-4 text-blue-500" />}
                        isExpanded={isStudyExpanded}
                        isSelected={isStudySelected}
                        hasChildren={study.num_series > 0}
                        badge={study.modalities_in_study}
                        onClick={() => handleStudySelect(study)}
                        onExpand={() => toggleStudyExpanded(study.study_instance_uid)}
                      />

                      {isStudyExpanded &&
                        selectedStudy?.study_instance_uid === study.study_instance_uid &&
                        seriesList.map((series) => {
                          const isSeriesExpanded = expandedSeries.has(
                            series.series_instance_uid
                          );
                          const isSeriesSelected =
                            selectedSeries?.series_instance_uid ===
                              series.series_instance_uid && !selectedInstance;

                          return (
                            <div key={series.pk}>
                              <TreeNode
                                label={`Series ${series.series_number ?? '-'}: ${series.series_description || series.modality}`}
                                icon={<FileImage className="h-4 w-4 text-green-500" />}
                                isExpanded={isSeriesExpanded}
                                isSelected={isSeriesSelected}
                                hasChildren={series.num_instances > 0}
                                level={1}
                                badge={`${series.num_instances} img`}
                                onClick={() => handleSeriesSelect(series)}
                                onExpand={() =>
                                  toggleSeriesExpanded(series.series_instance_uid)
                                }
                              />

                              {isSeriesExpanded &&
                                selectedSeries?.series_instance_uid ===
                                  series.series_instance_uid &&
                                instances.map((instance) => {
                                  const isInstanceSelected =
                                    selectedInstance?.sop_instance_uid ===
                                    instance.sop_instance_uid;

                                  return (
                                    <TreeNode
                                      key={instance.pk}
                                      label={`Instance ${instance.instance_number ?? '-'}`}
                                      icon={<File className="h-4 w-4 text-gray-500" />}
                                      isSelected={isInstanceSelected}
                                      hasChildren={false}
                                      level={2}
                                      badge={formatBytes(instance.file_size)}
                                      onClick={() => handleInstanceSelect(instance)}
                                    />
                                  );
                                })}
                            </div>
                          );
                        })}
                    </div>
                  );
                })}
              </div>
            )}
          </CardContent>
        </Card>

        <div className="lg:col-span-1">
          {selectedMetadata ? (
            <MetadataViewer
              title={selectedMetadata.title}
              data={selectedMetadata.data}
            />
          ) : (
            <Card className="h-full">
              <CardContent className="flex items-center justify-center h-[300px] text-muted-foreground">
                <div className="text-center">
                  <Info className="h-8 w-8 mx-auto mb-2 opacity-50" />
                  <p>Select a study, series, or instance to view details</p>
                </div>
              </CardContent>
            </Card>
          )}
        </div>
      </div>

      <Card>
        <CardHeader className="py-3">
          <CardTitle className="text-lg flex items-center gap-2">
            <Calendar className="h-4 w-4" />
            Studies Table View
          </CardTitle>
        </CardHeader>
        <CardContent>
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>Date</TableHead>
                <TableHead>Description</TableHead>
                <TableHead>Modality</TableHead>
                <TableHead>Accession #</TableHead>
                <TableHead>Series</TableHead>
                <TableHead>Instances</TableHead>
                <TableHead></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {filteredStudies.map((study) => (
                <TableRow
                  key={study.pk}
                  className={cn(
                    'cursor-pointer',
                    selectedStudy?.pk === study.pk && 'bg-muted'
                  )}
                  onClick={() => handleStudySelect(study)}
                >
                  <TableCell>{formatDate(study.study_date)}</TableCell>
                  <TableCell className="max-w-[200px] truncate">
                    {study.study_description || '-'}
                  </TableCell>
                  <TableCell>
                    <Badge variant="secondary">{study.modalities_in_study || '-'}</Badge>
                  </TableCell>
                  <TableCell>{study.accession_number || '-'}</TableCell>
                  <TableCell>{study.num_series}</TableCell>
                  <TableCell>{study.num_instances}</TableCell>
                  <TableCell>
                    <ChevronRight className="h-4 w-4 text-muted-foreground" />
                  </TableCell>
                </TableRow>
              ))}
            </TableBody>
          </Table>
        </CardContent>
      </Card>
    </div>
  );
}

function LegacyPatientsView() {
  const sessionGeneration = useSessionGeneration();
  const [search, setSearch] = useState('');
  const [selectedPatient, setSelectedPatient] = useState<Patient | null>(null);
  const [page, setPage] = useState(0);
  const pageSize = getPatientPageSize();

  const debouncedSearch = useDebounce(search, 300);

  const { data, isLoading, error } = useQuery<PaginatedResponse<Patient>>({
    queryKey: ['patients', sessionGeneration, debouncedSearch, page, pageSize],
    queryFn: () =>
      apiClient.getPatients({
        // The server matches a name exactly unless it ends in a wildcard, so typing finds names that start so.
        patient_name: debouncedSearch ? `${debouncedSearch.replace(/\*+$/, '')}*` : undefined,
        limit: pageSize,
        offset: page * pageSize,
      }),
  });

  const patients = error ? [] : data?.data || [];
  const total = error ? 0 : data?.pagination?.total || 0;
  const totalPages = Math.ceil(total / pageSize);

  const handleRowKeyDown = (event: KeyboardEvent<HTMLTableRowElement>, patient: Patient) => {
    if (event.key === 'Enter' || event.key === ' ') {
      event.preventDefault();
      setSelectedPatient(patient);
    }
  };

  if (selectedPatient) {
    return (
      <div className="space-y-6">
        <PatientBrowser
          patient={selectedPatient}
          onClose={() => setSelectedPatient(null)}
        />
      </div>
    );
  }

  return (
    <div className="space-y-6">
      <div>
        <h2 className="text-3xl font-bold tracking-tight">Patients</h2>
        <p className="text-muted-foreground">
          Browse and search patient records, studies, series, and instances
        </p>
      </div>

      <Card>
        <CardHeader>
          <CardTitle>Patient List</CardTitle>
          <CardDescription>Total: {total} patients</CardDescription>
        </CardHeader>
        <CardContent>
          <div className="mb-4 flex items-center space-x-2">
            <div className="relative flex-1">
              <Search className="absolute left-2.5 top-2.5 h-4 w-4 text-muted-foreground" />
              <Input
                placeholder="Search by patient name..."
                value={search}
                onChange={(e) => {
                  setSearch(e.target.value);
                  setPage(0);
                }}
                className="pl-8"
              />
            </div>
          </div>

          {isLoading ? (
            <div className="py-8 text-center text-muted-foreground">Loading patients...</div>
          ) : error ? (
            <ApiErrorNotice error={error} what="patients" />
          ) : patients.length === 0 ? (
            <div className="py-8 text-center text-muted-foreground">No patients found.</div>
          ) : (
            <>
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>Patient ID</TableHead>
                    <TableHead>Name</TableHead>
                    <TableHead>Birth Date</TableHead>
                    <TableHead>Sex</TableHead>
                    <TableHead></TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {patients.map((patient) => (
                    <TableRow
                      key={patient.pk}
                      tabIndex={0}
                      className="cursor-pointer focus:outline-none focus:ring-2 focus:ring-ring"
                      onClick={() => setSelectedPatient(patient)}
                      onKeyDown={(event) => handleRowKeyDown(event, patient)}
                    >
                      <TableCell className="font-medium">{patient.patient_id}</TableCell>
                      <TableCell>{patient.patient_name || '-'}</TableCell>
                      <TableCell>{formatDate(patient.birth_date)}</TableCell>
                      <TableCell>{patient.sex || '-'}</TableCell>
                      <TableCell>
                        <ChevronRight className="h-4 w-4 text-muted-foreground" />
                      </TableCell>
                    </TableRow>
                  ))}
                </TableBody>
              </Table>

              {totalPages > 1 && (
                <div className="mt-4 flex items-center justify-between">
                  <div className="text-sm text-muted-foreground">
                    Page {page + 1} of {totalPages}
                  </div>
                  <div className="space-x-2">
                    <Button
                      variant="outline"
                      size="sm"
                      onClick={() => setPage((p) => Math.max(0, p - 1))}
                      disabled={page === 0}
                    >
                      Previous
                    </Button>
                    <Button
                      variant="outline"
                      size="sm"
                      onClick={() => setPage((p) => Math.min(totalPages - 1, p + 1))}
                      disabled={page >= totalPages - 1}
                    >
                      Next
                    </Button>
                  </div>
                </div>
              )}
            </>
          )}
        </CardContent>
      </Card>
    </div>
  );
}

export function PatientsPage() {
  return isProtectedPatientReadMode() ? <ProtectedPatientsView /> : <LegacyPatientsView />;
}
