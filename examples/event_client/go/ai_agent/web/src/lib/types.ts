/** 后端通用分页返回结构（pg.Page[T]） */
export interface PageResult<T> {
  items: T[] | null
  total: number
  page: number
  page_size: number
}

/** GET /admin/v1/auth/me */
export interface MeInfo {
  user_id: number
  username: string
  role: string
  tenant_id: string
}

/** POST /admin/v1/auth/login */
export interface LoginResult {
  access_token: string
  refresh_token: string
  expires_at: number
  user_id: number
  role: string
  tenant_id: string
}

/** GET /admin/v1/db/schema 中的单表元数据 */
export interface TableMeta {
  name: string
  display_name: string
  route_path: string
  module: string
  table_name: string
  pk_column: string
  id_kind: string
  tenant_column: string
  is_tenant: boolean
  select_cols: string[] | null
  write_cols: string[] | null
}

export interface TenantRow {
  tenant_id: string
  name: string
  display_name?: string
  industry?: string
  enabled?: boolean
}

/** 外呼任务（GET /campaign/tasks 里的 task） */
export interface CampaignTask {
  campaign_id: string
  tenant_id: string
  name: string
  display_name: string
  flow_template_id: number
  flow_template_name: string
  scenario_id: string
  line_group: string
  number_group_id: string
  concurrent_limit: number
  caller_id: string
  status: string
  priority: number
  total_count: number
  dialed_count: number
  connected_count: number
  success_count: number
  failure_count: number
  answer_rate: number
  time_window_start: string
  time_window_end: string
  voicemail_strategy: string
  dnc_enabled: boolean
  retry_max_attempts: number
  retry_intervals_min: string
  scheduled_at?: string | null
  started_at?: string | null
  finished_at?: string | null
  created_at: string
  updated_at: string
  pool_total: number
  pool_pending: number
  pool_success: number
  pool_failed: number
  pool_dnc: number
}

/** 运行时统计（内存调度器快照） */
export interface CampaignRuntime {
  campaign_id: string
  status: string
  dialed: number
  connected: number
  success: number
  failure: number
  in_flight: number
  concurrent: number
  started_at: string
  last_error?: string
}

export interface CampaignPoolStats {
  total: number
  pending: number
  dialing: number
  success: number
  failed: number
  dnc: number
}

export interface CampaignNumber {
  record_id: number
  group_id?: string | null
  phone: string
  name: string
  status: string
  attempt: number
  last_result: string
}
