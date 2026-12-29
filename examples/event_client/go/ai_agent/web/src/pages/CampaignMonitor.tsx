import { useCallback, useEffect, useMemo, useState, type ReactNode } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Col,
  DatePicker,
  Drawer,
  Empty,
  Input,
  InputNumber,
  Modal,
  Progress,
  Row,
  Select,
  Space,
  Statistic,
  Steps,
  Switch,
  Table,
  Tabs,
  Tag,
  TimePicker,
  Typography,
} from 'antd'
import type { TableProps } from 'antd'
import {
  DeleteOutlined,
  EditOutlined,
  EyeOutlined,
  ImportOutlined,
  PauseCircleOutlined,
  PlayCircleOutlined,
  PlusOutlined,
  ReloadOutlined,
  SettingOutlined,
  StopOutlined,
  UndoOutlined,
} from '@ant-design/icons'
import dayjs, { type Dayjs } from 'dayjs'
import { api, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import { CUSTOMER_TAG_OPTIONS, customerTagMeta } from '../lib/customerTags'
import type {
  CampaignNumber,
  CampaignPoolStats,
  CampaignRuntime,
  CampaignTask,
  CampaignTimeWindow,
  DialSettings,
  PageResult,
} from '../lib/types'

/* ------------------------------------------------------------------ */
/* 后端返回结构（与 server 端 handler 一一对应）                        */
/* ------------------------------------------------------------------ */

interface TemplateOption {
  template_id: number
  name: string
  status: string
  node_count: number
}

interface LineGroupOption {
  id: string
  name: string
}

interface NumberGroupOption {
  id: string
  name: string
  total: number
  ready: number
}

interface OptionsResp {
  templates?: TemplateOption[] | null
  line_groups?: LineGroupOption[] | null
  number_groups?: NumberGroupOption[] | null
  outbound_app?: string
  concurrency?: { platform_max: number; reserved: number; inflight: number; available: number } | null
}

interface TaskListItem {
  task: CampaignTask
  runtime?: CampaignRuntime | null
}

interface TaskListResp {
  items?: TaskListItem[] | null
  total: number
  page: number
  page_size: number
}

interface LiveResp {
  task: CampaignTask
  pool: CampaignPoolStats
  runtime: CampaignRuntime
  running: boolean
}

interface CreateResp {
  task?: CampaignTask
  imported?: number
  skipped?: number
  import_error?: string
  pool?: CampaignPoolStats
  campaign_id?: string
}

interface ImportResp {
  imported: number
  invalid: number
  errors?: string[] | null
  pool?: CampaignPoolStats
}

interface ImportGroupResp {
  imported: number
  skipped: number
  pool?: CampaignPoolStats
}

interface ResetResp {
  reset: number
  pool?: CampaignPoolStats
}

/* ------------------------------------------------------------------ */
/* 常量与纯函数                                                        */
/* ------------------------------------------------------------------ */

const STATUS_TABS = [
  { key: '', label: '全部' },
  { key: 'draft', label: '草稿' },
  { key: 'scheduled', label: '定时' },
  { key: 'running', label: '运行中' },
  { key: 'paused', label: '已暂停' },
  { key: 'finished', label: '已完成' },
  { key: 'failed', label: '失败' },
]

const POOL_TABS = [
  { key: '', label: '全部' },
  { key: 'pending', label: '待拨' },
  { key: 'dialing', label: '拨打中' },
  { key: 'connected', label: '通话中' },
  { key: 'success', label: '已接通' },
  { key: 'no_answer', label: '未接听' },
  { key: 'failed', label: '失败' },
  { key: 'skipped', label: '频次跳过' },
  { key: 'dnc', label: '黑名单' },
]

const VOICEMAIL_OPTIONS = [
  { value: '', label: '默认' },
  { value: 'skip', label: '跳过语音信箱' },
  { value: 'call_again', label: '稍后重拨' },
  { value: 'leave_msg', label: '留言' },
]

const WIZARD_STEPS = ['基本信息', '话术与线路', '号码来源', '调度与重试']

const STATUS_LABEL: Record<string, string> = {
  draft: '草稿',
  scheduled: '定时',
  running: '运行中',
  paused: '已暂停',
  finished: '已完成',
  failed: '失败',
}

/** 与旧页面 Tag 语义一致：草稿灰 / 定时靛蓝 / 运行绿 / 暂停琥珀 / 完成灰 / 失败红 */
const STATUS_COLOR: Record<string, string> = {
  draft: 'default',
  scheduled: 'geekblue',
  running: 'green',
  paused: 'orange',
  finished: 'default',
  failed: 'red',
}

/** 客户分类标签由 lib/customerTags 统一维护（客户库页面共用） */

const NUM_STATUS_META: Record<string, { label: string; color: string }> = {
  pending: { label: '待拨', color: 'blue' },
  dialing: { label: '拨打中', color: 'gold' },
  connected: { label: '通话中', color: 'cyan' },
  success: { label: '已接通', color: 'green' },
  done: { label: '已接通', color: 'green' },
  no_answer: { label: '未接听', color: 'orange' },
  failed: { label: '失败', color: 'red' },
  skipped: { label: '频次跳过', color: 'default' },
  dnc: { label: '黑名单', color: 'default' },
  do_not_call: { label: '黑名单', color: 'default' },
}

function statusLabel(s?: string | null): string {
  return (s && STATUS_LABEL[s]) || s || '草稿'
}

function statusColor(s?: string | null): string {
  return (s && STATUS_COLOR[s]) || 'default'
}

function barColor(s?: string | null): string {
  if (s === 'running') return '#52c41a'
  if (s === 'finished') return '#8c8c8c'
  if (s === 'failed') return '#ff4d4f'
  return '#1677ff'
}

function numLabel(s?: string | null): string {
  return (s && NUM_STATUS_META[s]?.label) || s || '-'
}

function numColor(s?: string | null): string {
  return (s && NUM_STATUS_META[s]?.color) || 'default'
}

/** 进度 = (成功 + 失败 + 黑名单 + 跳过) / 号码总量 */
function progressOf(t: CampaignTask): number {
  const total = Number(t.pool_total) || 0
  if (!total) return 0
  const done =
    (Number(t.pool_success) || 0) +
    (Number(t.pool_failed) || 0) +
    (Number(t.pool_dnc) || 0) +
    (Number(t.pool_skipped) || 0)
  return Math.min(100, Math.round((done * 100) / total))
}

/** 接通率 = 真正接通的号码 / 号码总量（未接通不计数） */
function answerRate(t: CampaignTask): number {
  const total = Number(t.pool_total) || 0
  if (!total) return 0
  const answered = Number(t.pool_answered) || Number(t.pool_success) || 0
  return (answered * 100) / total
}

function rateColor(rate: number): string {
  if (rate >= 40) return '#389e0d'
  if (rate >= 15) return '#d46b08'
  return '#8c8c8c'
}

/** 统一错误文案：优先取后端返回的 error 原文 */
function errText(e: unknown): string {
  if (e instanceof Error) return e.message
  if (typeof e === 'string') return e
  return String(e)
}

/** 任务的可拨时段文案：多时段优先，其次旧的单时间窗，都没有即全天 */
function windowsText(t: CampaignTask): string {
  const wins = t.time_windows || []
  if (wins.length) return wins.map((w) => `${w.start}-${w.end}`).join('、')
  if (t.time_window_start && t.time_window_end) return `${t.time_window_start}-${t.time_window_end}`
  return '全天'
}

/** "HH:mm" -> Dayjs（后端时间窗字段就是这种格式） */
function parseHM(v?: string | null): Dayjs | null {
  if (!v) return null
  const m = /^(\d{1,2}):(\d{2})/.exec(v)
  if (!m) return null
  return dayjs().hour(Number(m[1])).minute(Number(m[2])).second(0).millisecond(0)
}

function parseDT(v?: string | null): Dayjs | null {
  if (!v) return null
  const d = dayjs(v)
  return d.isValid() ? d : null
}

function fmtDT(v?: string | null): string {
  const d = parseDT(v)
  return d ? d.format('MM-DD HH:mm') : '-'
}

/* ------------------------------------------------------------------ */
/* 向导表单模型                                                        */
/* ------------------------------------------------------------------ */

/** 向导里的单个时段（TimePicker 的空值用 null 表示） */
interface WizardWindow {
  start: Dayjs | null
  end: Dayjs | null
}

interface WizardForm {
  name: string
  display_name: string
  concurrent_limit: number
  caller_id: string
  flow_template_id: number
  line_group: string
  dnc_enabled: boolean
  voicemail_strategy: string
  number_group_id: string
  import_group_now: boolean
  csv: string
  time_windows: WizardWindow[]
  /** 整体区间：哪几天呼（留空 = 不限日期） */
  date_range: [Dayjs, Dayjs] | null
  scheduled_at: Dayjs | null
  retry_max_attempts: number
  retry_intervals_min: string
  dedup_days: number
  daily_call_limit: number | null
  dnc_on_refuse: boolean
  caller_pool_text: string
}

const EMPTY_WIZARD: WizardForm = {
  name: '',
  display_name: '',
  concurrent_limit: 10,
  caller_id: '',
  flow_template_id: 0,
  line_group: '',
  dnc_enabled: true,
  voicemail_strategy: '',
  number_group_id: '',
  import_group_now: false,
  csv: '',
  time_windows: [],
  date_range: null,
  scheduled_at: null,
  retry_max_attempts: 3,
  retry_intervals_min: '5,30,120',
  dedup_days: 0,
  daily_call_limit: null,
  dnc_on_refuse: true,
  caller_pool_text: '',
}

/** 某个 HH:mm 的 Dayjs（dayjs 的日期部分无关紧要，只取时分） */
function hm(hour: number, minute: number): Dayjs {
  return dayjs().hour(hour).minute(minute).second(0).millisecond(0)
}

/** 新建任务默认作息：上午 + 下午（中间为午休） */
function defaultWindows(): WizardWindow[] {
  return [
    { start: hm(9, 0), end: hm(12, 0) },
    { start: hm(13, 0), end: hm(18, 0) },
  ]
}

/** 每次打开向导都拿一份全新的默认值，避免共享数组被改 */
function makeEmptyWizard(): WizardForm {
  return { ...EMPTY_WIZARD, time_windows: defaultWindows() }
}

/** 向导/表单里的字段标签 */
function Field(props: { label: string; required?: boolean; hint?: string; children: ReactNode }) {
  return (
    <div style={{ marginBottom: 12 }}>
      <div style={{ fontSize: 12, color: '#64748b', marginBottom: 4 }}>
        {props.label}
        {props.required ? <span style={{ color: '#ff4d4f' }}> *</span> : null}
      </div>
      {props.children}
      {props.hint ? <div style={{ fontSize: 11, color: '#94a3b8', marginTop: 3 }}>{props.hint}</div> : null}
    </div>
  )
}

/* ------------------------------------------------------------------ */
/* 页面                                                                */
/* ------------------------------------------------------------------ */

export default function CampaignMonitor() {
  const { message, modal } = App.useApp()
  const tenantId = useTenantId()
  const base = useMemo(() => (tenantId ? `${tenantBase(tenantId)}/campaign` : ''), [tenantId])

  /* ---------------- 列表 ---------------- */
  const [items, setItems] = useState<TaskListItem[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [status, setStatus] = useState('')
  const [keyword, setKeyword] = useState('')
  const [keywordInput, setKeywordInput] = useState('')
  const [loading, setLoading] = useState(false)
  const [refreshing, setRefreshing] = useState(false)
  const [listError, setListError] = useState('')

  /* ---------------- 下拉数据 ---------------- */
  const [options, setOptions] = useState<{
    templates: TemplateOption[]
    line_groups: LineGroupOption[]
    number_groups: NumberGroupOption[]
    outbound_app: string
    concurrency: { platform_max: number; reserved: number; inflight: number; available: number } | null
  }>({ templates: [], line_groups: [], number_groups: [], outbound_app: '', concurrency: null })

  /* ---------------- 向导 ---------------- */
  const [wizardOpen, setWizardOpen] = useState(false)
  const [wizardStep, setWizardStep] = useState(0)
  const [saving, setSaving] = useState(false)
  const [editingId, setEditingId] = useState<string | null>(null)
  const [wf, setWf] = useState<WizardForm>(makeEmptyWizard)

  /* ---------------- 频次设置（租户级） ---------------- */
  const [dialSettings, setDialSettings] = useState<DialSettings | null>(null)
  const [settingsOpen, setSettingsOpen] = useState(false)
  const [settingsSaving, setSettingsSaving] = useState(false)
  const [settingsForm, setSettingsForm] = useState({ daily_call_limit: 1, default_dedup_days: 0 })

  /* ---------------- 详情抽屉 ---------------- */
  const [detailOpen, setDetailOpen] = useState(false)
  const [detailTask, setDetailTask] = useState<CampaignTask | null>(null)
  const [detailPool, setDetailPool] = useState<CampaignPoolStats | null>(null)
  const [detailRuntime, setDetailRuntime] = useState<CampaignRuntime | null>(null)
  const [importGroupId, setImportGroupId] = useState<string>('')

  const [numbers, setNumbers] = useState<CampaignNumber[]>([])
  const [numTotal, setNumTotal] = useState(0)
  const [numPage, setNumPage] = useState(1)
  const [numPageSize, setNumPageSize] = useState(20)
  const [numStatus, setNumStatus] = useState('')
  const [numTag, setNumTag] = useState('')
  const [numKeyword, setNumKeyword] = useState('')
  const [numKeywordInput, setNumKeywordInput] = useState('')
  const [numLoading, setNumLoading] = useState(false)

  const detailId = detailTask ? detailTask.campaign_id : ''

  const setField = <K extends keyof WizardForm>(key: K, value: WizardForm[K]) => {
    setWf((prev) => Object.assign({}, prev, { [key]: value }))
  }

  /** 修改第 idx 个时段的开始/结束 */
  const patchWindow = (idx: number, key: 'start' | 'end', value: Dayjs | null) => {
    setWf((prev) => ({
      ...prev,
      time_windows: prev.time_windows.map((w, i) => (i === idx ? { ...w, [key]: value } : w)),
    }))
  }

  const addWindow = () => {
    setWf((prev) =>
      prev.time_windows.length >= 8
        ? prev
        : { ...prev, time_windows: [...prev.time_windows, { start: null, end: null }] },
    )
  }

  const removeWindow = (idx: number) => {
    setWf((prev) => ({ ...prev, time_windows: prev.time_windows.filter((_, i) => i !== idx) }))
  }

  /* ---------------------------- 加载 ---------------------------- */

  const loadOptions = useCallback(async () => {
    if (!base) return
    try {
      const r = await api.get<OptionsResp>(`${base}/options`)
      setOptions({
        templates: r.templates || [],
        line_groups: r.line_groups || [],
        number_groups: r.number_groups || [],
        outbound_app: r.outbound_app || '',
        concurrency: r.concurrency || null,
      })
    } catch (e) {
      message.error(`加载下拉数据失败：${errText(e)}`)
    }
  }, [base, message])

  /** 租户频次策略：向导新建时预填去重天数，设置弹窗里可改 */
  const loadSettings = useCallback(async () => {
    if (!base) return
    try {
      const s = await api.get<DialSettings>(`${base}/settings`)
      setDialSettings(s)
    } catch {
      setDialSettings(null)
    }
  }, [base])

  useEffect(() => {
    void loadSettings()
  }, [loadSettings])

  const openSettings = () => {
    setSettingsForm({
      daily_call_limit: Number(dialSettings?.daily_call_limit ?? 1),
      default_dedup_days: Number(dialSettings?.default_dedup_days ?? 0),
    })
    setSettingsOpen(true)
  }

  const saveSettings = async () => {
    if (!base) return
    setSettingsSaving(true)
    try {
      const s = await api.put<DialSettings>(`${base}/settings`, settingsForm)
      setDialSettings(s)
      setSettingsOpen(false)
      message.success('频次设置已保存（重启任务后生效）')
    } catch (e) {
      message.error(`保存失败：${errText(e)}`)
    } finally {
      setSettingsSaving(false)
    }
  }

  /** silent=true 用于 3s 轮询，不切换 loading、不弹错误（避免刷屏） */
  const loadTasks = useCallback(
    async (silent?: boolean) => {
      if (!base) return
      if (!silent) setLoading(true)
      try {
        const r = await api.get<TaskListResp>(
          `${base}/tasks${qs({ status, keyword, page, page_size: pageSize })}`,
        )
        setItems(r.items || [])
        setTotal(Number(r.total) || 0)
        if (!silent) setListError('')
      } catch (e) {
        if (!silent) {
          setListError(errText(e))
          message.error(`加载任务失败：${errText(e)}`)
        }
      } finally {
        if (!silent) setLoading(false)
      }
    },
    [base, status, keyword, page, pageSize, message],
  )

  const reload = useCallback(async () => {
    setRefreshing(true)
    try {
      await Promise.all([loadOptions(), loadTasks()])
      message.success('已刷新')
    } finally {
      setRefreshing(false)
    }
  }, [loadOptions, loadTasks, message])

  /** 首次进入与筛选条件变化时加载列表 */
  useEffect(() => {
    void loadTasks()
  }, [loadTasks])

  useEffect(() => {
    void loadOptions()
  }, [loadOptions])

  /** 列表 3s 轮询：页面隐藏时跳过 */
  useEffect(() => {
    const timer = window.setInterval(() => {
      if (document.hidden) return
      void loadTasks(true)
    }, 3000)
    return () => window.clearInterval(timer)
  }, [loadTasks])

  /* ---------------------------- 详情 ---------------------------- */

  const loadLive = useCallback(async () => {
    if (!base || !detailId) return
    try {
      const r = await api.get<LiveResp>(`${base}/tasks/${encodeURIComponent(detailId)}/live`)
      const task = r.task || null
      if (task) {
        setDetailTask(task)
        // 同步回列表，避免列表与详情不一致
        setItems((prev) =>
          prev.map((it) =>
            it.task.campaign_id === detailId ? { task, runtime: r.runtime || null } : it,
          ),
        )
      }
      setDetailPool(r.pool || null)
      setDetailRuntime(r.runtime || null)
    } catch {
      // 轮询失败保持静默，避免打断用户
    }
  }, [base, detailId])

  const loadNumbers = useCallback(
    async (silent?: boolean) => {
      if (!base || !detailId) return
      if (!silent) setNumLoading(true)
      try {
        const r = await api.get<PageResult<CampaignNumber>>(
          `${base}/tasks/${encodeURIComponent(detailId)}/numbers${qs({
            status: numStatus,
            tag: numTag,
            keyword: numKeyword,
            page: numPage,
            page_size: numPageSize,
          })}`,
        )
        setNumbers(r.items || [])
        setNumTotal(Number(r.total) || 0)
      } catch (e) {
        if (!silent) message.error(`加载号码失败：${errText(e)}`)
      } finally {
        if (!silent) setNumLoading(false)
      }
    },
    [base, detailId, numStatus, numTag, numKeyword, numPage, numPageSize, message],
  )

  const openDetail = (t: CampaignTask) => {
    setDetailTask(t)
    setDetailPool(null)
    setDetailRuntime(null)
    setNumbers([])
    setNumTotal(0)
    setNumPage(1)
    setNumStatus('')
    setNumTag('')
    setNumKeyword('')
    setNumKeywordInput('')
    setImportGroupId('')
    setDetailOpen(true)
  }

  const closeDetail = () => setDetailOpen(false)

  /** 抽屉打开期间 3s 刷新实时指标；关闭/卸载时清理 timer */
  useEffect(() => {
    if (!detailOpen || !detailId) return
    void loadLive()
    const timer = window.setInterval(() => {
      if (document.hidden) return
      void loadLive()
    }, 3000)
    return () => window.clearInterval(timer)
  }, [detailOpen, detailId, loadLive])

  useEffect(() => {
    if (!detailOpen || !detailId) return
    void loadNumbers()
  }, [detailOpen, detailId, loadNumbers])

  /* ---------------------------- 任务操作 ---------------------------- */

  /** 启动失败时把后端 error 原文完整展示出来 */
  const startTask = async (t: CampaignTask) => {
    if (!base) return
    try {
      const r = await api.post<{ status?: string }>(
        `${base}/tasks/${encodeURIComponent(t.campaign_id)}/start`,
      )
      message.success(`已启动：${t.display_name || t.name}${r?.status ? `（${statusLabel(r.status)}）` : ''}`)
      await loadTasks(true)
      if (detailOpen && detailTask && detailTask.campaign_id === t.campaign_id) await loadLive()
    } catch (e) {
      modal.error({
        title: '启动失败',
        width: 560,
        content: (
          <div style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontSize: 12 }}>
            {errText(e)}
          </div>
        ),
      })
    }
  }

  const pauseTask = async (t: CampaignTask) => {
    if (!base) return
    try {
      await api.post(`${base}/tasks/${encodeURIComponent(t.campaign_id)}/pause`)
      message.success('已暂停')
      await loadTasks(true)
      if (detailOpen) await loadLive()
    } catch (e) {
      message.error(`暂停失败：${errText(e)}`)
    }
  }

  /** 继续（从 paused 恢复）：保留本轮进度，不清零 dialed_count */
  const resumeTask = async (t: CampaignTask) => {
    if (!base) return
    try {
      const r = await api.post<{ status?: string; message?: string }>(
        `${base}/tasks/${encodeURIComponent(t.campaign_id)}/resume`,
      )
      message.success(r?.message || `已继续：${t.display_name || t.name}`)
      await loadTasks(true)
      if (detailOpen && detailTask && detailTask.campaign_id === t.campaign_id) await loadLive()
    } catch (e) {
      modal.error({
        title: '继续失败',
        width: 560,
        content: (
          <div style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontSize: 12 }}>
            {errText(e)}
          </div>
        ),
      })
    }
  }

  const stopTask = (t: CampaignTask) => {
    if (!base) return
    modal.confirm({
      title: '停止任务',
      content: `停止「${t.display_name || t.name}」后将结束本轮外呼（号码池保留，可重置后重新启动）。确定继续？`,
      okText: '停止',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.post(`${base}/tasks/${encodeURIComponent(t.campaign_id)}/stop`)
          message.success('已停止')
          await loadTasks(true)
          if (detailOpen) await loadLive()
        } catch (e) {
          message.error(`停止失败：${errText(e)}`)
        }
      },
    })
  }

  const deleteTask = (t: CampaignTask) => {
    if (!base) return
    modal.confirm({
      title: '删除任务',
      content: `删除任务「${t.display_name || t.name}」及其号码池？不可恢复。`,
      okText: '删除',
      okType: 'danger',
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/tasks/${encodeURIComponent(t.campaign_id)}`)
          if (detailTask && detailTask.campaign_id === t.campaign_id) setDetailOpen(false)
          message.success('已删除')
          await loadTasks()
        } catch (e) {
          message.error(`删除失败：${errText(e)}`)
        }
      },
    })
  }

  const resetPool = () => {
    if (!base || !detailId) return
    modal.confirm({
      title: '重置号码池',
      content: '将号码池全部重置为待拨状态（黑名单记录保留）？',
      okText: '重置',
      cancelText: '取消',
      onOk: async () => {
        try {
          const r = await api.post<ResetResp>(`${base}/tasks/${encodeURIComponent(detailId)}/reset`)
          message.success(`已重置 ${Number(r.reset) || 0} 个号码`)
          await Promise.all([loadNumbers(true), loadLive(), loadTasks(true)])
        } catch (e) {
          message.error(`重置失败：${errText(e)}`)
        }
      },
    })
  }

  const importGroupToDetail = async () => {
    if (!base || !detailId) return
    if (!importGroupId) {
      message.warning('请先选择要导入的号码组')
      return
    }
    try {
      const r = await api.post<ImportGroupResp>(
        `${base}/tasks/${encodeURIComponent(detailId)}/import-group`,
        { group_id: importGroupId },
      )
      message.success(`导入 ${Number(r.imported) || 0} 个，跳过重复 ${Number(r.skipped) || 0} 个`)
      await Promise.all([loadNumbers(true), loadLive(), loadTasks(true), loadOptions()])
    } catch (e) {
      message.error(`导入失败：${errText(e)}`)
    }
  }

  /* ---------------------------- 向导 ---------------------------- */

  const openCreate = () => {
    setEditingId(null)
    // 新建任务按租户频次策略预填去重天数（仍可在向导里改）
    setWf({ ...makeEmptyWizard(), dedup_days: Number(dialSettings?.default_dedup_days ?? 0) })
    setWizardStep(0)
    setWizardOpen(true)
  }

  const openEdit = async (t: CampaignTask) => {
    if (!base) return
    try {
      const r = await api.get<CampaignTask | { task: CampaignTask }>(
        `${base}/tasks/${encodeURIComponent(t.campaign_id)}`,
      )
      const full: CampaignTask = 'task' in r ? r.task : r
      // 多时段优先；老数据只有单时间窗时也映射成一条时段，避免编辑后被清空
      const wins: WizardWindow[] = (full.time_windows || []).map((w) => ({
        start: parseHM(w.start),
        end: parseHM(w.end),
      }))
      if (!wins.length && (full.time_window_start || full.time_window_end)) {
        wins.push({ start: parseHM(full.time_window_start), end: parseHM(full.time_window_end) })
      }
      setEditingId(full.campaign_id || t.campaign_id)
      setWf({
        name: full.name || '',
        display_name: full.display_name || '',
        concurrent_limit: Number(full.concurrent_limit) || 10,
        caller_id: full.caller_id || '',
        flow_template_id: Number(full.flow_template_id) || 0,
        line_group: full.line_group || '',
        dnc_enabled: !!full.dnc_enabled,
        voicemail_strategy: full.voicemail_strategy || '',
        number_group_id: full.number_group_id || '',
        import_group_now: false,
        csv: '',
        time_windows: wins,
        date_range: full.start_date
          ? ([dayjs(full.start_date), dayjs(full.end_date || full.start_date)] as [Dayjs, Dayjs])
          : null,
        scheduled_at: parseDT(full.scheduled_at),
        retry_max_attempts: Number(full.retry_max_attempts) || 0,
        retry_intervals_min: full.retry_intervals_min || '',
        dedup_days: Number(full.dedup_days) || 0,
        daily_call_limit: full.daily_call_limit == null ? null : Number(full.daily_call_limit),
        dnc_on_refuse: full.dnc_on_refuse !== false,
        caller_pool_text: (full.caller_id_pool || []).join('\n'),
      })
      setWizardStep(0)
      setWizardOpen(true)
    } catch (e) {
      message.error(`读取任务失败：${errText(e)}`)
    }
  }

  const closeWizard = () => {
    setWizardOpen(false)
    setSaving(false)
  }

  const goNext = () => {
    if (wizardStep === 0) {
      if (!wf.name.trim()) {
        message.error('请填写任务名称')
        return
      }
      if (!wf.concurrent_limit || wf.concurrent_limit < 1 || wf.concurrent_limit > 2000) {
        message.error('并发上限需在 1-2000 之间')
        return
      }
    }
    if (wizardStep === 1 && !wf.flow_template_id) {
      message.error('请选择话术模板')
      return
    }
    if (wizardStep === 2) {
      if (wf.import_group_now && !wf.number_group_id) {
        message.error('已勾选「立即导入」，请选择号码组')
        return
      }
      if (!wf.number_group_id && !wf.csv.trim()) {
        message.warning('未选择号码来源：任务创建后需在详情抽屉中导入号码才能启动')
      }
    }
    setWizardStep((s) => Math.min(WIZARD_STEPS.length - 1, s + 1))
  }

  const submitWizard = async () => {
    if (!base) return
    // 时段：空行忽略；必须成对；起止不能相同（否则等于全天）
    const windows: CampaignTimeWindow[] = []
    for (const w of wf.time_windows) {
      if (!w.start && !w.end) continue
      if (!w.start || !w.end) {
        message.error('时段需成对填写（开始与结束）')
        return
      }
      const start = w.start.format('HH:mm')
      const end = w.end.format('HH:mm')
      if (start === end) {
        message.error(`时段开始与结束不能相同（${start}）`)
        return
      }
      windows.push({ start, end })
    }
    const intervals = wf.retry_intervals_min.trim()
    if (intervals && !/^\d+(\s*,\s*\d+)*$/.test(intervals)) {
      message.error('重试间隔应为逗号分隔的分钟数，如 5,30,120')
      return
    }

    const payload = {
      name: wf.name.trim(),
      display_name: wf.display_name.trim(),
      flow_template_id: Number(wf.flow_template_id) || 0,
      line_group: wf.line_group,
      number_group_id: wf.number_group_id,
      concurrent_limit: Number(wf.concurrent_limit) || 10,
      caller_id: wf.caller_id.trim(),
      // 旧单时间窗字段同步第一段，兼容呼叫任务页与旧接口
      time_window_start: windows[0]?.start || '',
      time_window_end: windows[0]?.end || '',
      time_windows: windows,
      voicemail_strategy: wf.voicemail_strategy,
      dnc_enabled: !!wf.dnc_enabled,
      retry_max_attempts: Number(wf.retry_max_attempts) || 0,
      retry_intervals_min: intervals,
      dedup_days: Number(wf.dedup_days) || 0,
      daily_call_limit: wf.daily_call_limit == null ? null : Number(wf.daily_call_limit),
      dnc_on_refuse: !!wf.dnc_on_refuse,
      caller_id_pool: wf.caller_pool_text
        .split(/[\s,，;；]+/)
        .map((s) => s.trim())
        .filter(Boolean),
      // 整体区间：RangePicker 只取日期，后端存 DATE（空 = 不限）
      start_date: wf.date_range?.[0] ? wf.date_range[0].format('YYYY-MM-DD') : '',
      end_date: wf.date_range?.[1] ? wf.date_range[1].format('YYYY-MM-DD') : '',
      scheduled_at: wf.scheduled_at ? wf.scheduled_at.format('YYYY-MM-DDTHH:mm') : '',
    }

    setSaving(true)
    try {
      // ---------- 编辑 ----------
      if (editingId) {
        const id = encodeURIComponent(editingId)
        await api.put(`${base}/tasks/${id}`, payload)
        if (!payload.scheduled_at) {
          await api.post(`${base}/tasks/${id}/schedule`, { scheduled_at: '' })
        }
        message.success('任务已保存')
        closeWizard()
        await Promise.all([loadTasks(), loadOptions()])
        if (detailOpen && detailTask && detailTask.campaign_id === editingId) await loadLive()
        return
      }

      // ---------- 新建 ----------
      const created = await api.post<CreateResp>(`${base}/tasks`, {
        ...payload,
        import_group_now: !!wf.import_group_now,
      })
      const newId = created.campaign_id || created.task?.campaign_id || ''

      // 手工粘贴的号码与号码组导入可叠加
      if (newId && wf.csv.trim()) {
        await api.post<ImportResp>(`${base}/tasks/${encodeURIComponent(newId)}/import`, {
          csv: wf.csv,
        })
      }
      // 未填定时启动时显式清除，确保任务落在 draft
      if (newId && !payload.scheduled_at) {
        await api.post(`${base}/tasks/${encodeURIComponent(newId)}/schedule`, { scheduled_at: '' })
      }

      closeWizard()
      await Promise.all([loadTasks(), loadOptions()])

      if (created.import_error) {
        modal.error({
          title: '任务已创建，但号码导入失败',
          width: 560,
          content: (
            <div style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontSize: 12 }}>
              {created.import_error}
            </div>
          ),
        })
      } else {
        message.success(
          wf.import_group_now
            ? `任务已创建（已导入 ${Number(created.imported) || 0} 个号码，跳过 ${Number(created.skipped) || 0} 个）`
            : '任务已创建',
        )
      }
    } catch (e) {
      message.error(`${editingId ? '保存' : '创建'}失败：${errText(e)}`)
    } finally {
      setSaving(false)
    }
  }

  /* ---------------------------- 渲染片段 ---------------------------- */

  const counts = useMemo(() => {
    const sum = (pick: (t: CampaignTask) => number) =>
      items.reduce((acc, it) => acc + (Number(pick(it.task)) || 0), 0)
    return {
      running: items.filter((it) => it.task.status === 'running').length,
      scheduled: items.filter((it) => it.task.status === 'scheduled').length,
      paused: items.filter((it) => it.task.status === 'paused').length,
      poolTotal: sum((t) => t.pool_total),
      poolSuccess: sum((t) => t.pool_success),
    }
  }, [items])

  const taskColumns: TableProps<TaskListItem>['columns'] = [
    {
      title: '任务',
      key: 'name',
      width: 220,
      render: (_v, r) => (
        <div>
          <div style={{ fontWeight: 600 }}>{r.task.display_name || r.task.name}</div>
          <div className="mono" style={{ fontSize: 10, color: '#8c8c8c' }}>
            {r.task.campaign_id}
          </div>
        </div>
      ),
    },
    {
      title: '话术模板',
      key: 'template',
      width: 170,
      render: (_v, r) => (
        <span style={{ fontSize: 12 }}>
          {r.task.flow_template_name ||
            (r.task.flow_template_id ? `#${r.task.flow_template_id}` : '未选择')}
        </span>
      ),
    },
    {
      title: '号码组 / 线路组',
      key: 'line_group',
      width: 150,
      render: (_v, r) => (
        <div style={{ fontSize: 12 }}>
          <div>{r.task.number_group_id || '—'}</div>
          <div style={{ fontSize: 11, color: '#8c8c8c' }}>{r.task.line_group || '默认线路'}</div>
        </div>
      ),
    },
    {
      title: '状态',
      key: 'status',
      width: 92,
      align: 'center',
      render: (_v, r) => (
        <Tag color={statusColor(r.task.status)} style={{ marginInlineEnd: 0 }}>
          {statusLabel(r.task.status)}
        </Tag>
      ),
    },
    {
      title: '进度',
      key: 'progress',
      width: 210,
      render: (_v, r) => {
        const p = progressOf(r.task)
        const rate = answerRate(r.task)
        return (
          <div>
            <Progress
              percent={p}
              size="small"
              showInfo={false}
              strokeColor={barColor(r.task.status)}
            />
            <div style={{ fontSize: 10, color: '#8c8c8c' }}>
              已拨 {r.task.dialed_count || 0}/{r.task.pool_total || 0} · 接通 {r.task.pool_answered || 0} ·
              成功率 {rate.toFixed(1)}%
            </div>
          </div>
        )
      },
    },
    {
      title: '待拨/成功/失败',
      key: 'pool',
      width: 130,
      align: 'center',
      render: (_v, r) => (
        <span style={{ fontSize: 12 }}>
          <span style={{ color: '#1677ff' }}>{r.task.pool_pending || 0}</span>
          <span style={{ color: '#d9d9d9' }}> / </span>
          <span style={{ color: '#389e0d' }}>{r.task.pool_success || 0}</span>
          <span style={{ color: '#d9d9d9' }}> / </span>
          <span style={{ color: '#ff4d4f' }}>{r.task.pool_failed || 0}</span>
        </span>
      ),
    },
    {
      title: '接通率',
      key: 'rate',
      width: 88,
      align: 'center',
      render: (_v, r) => {
        const rate = answerRate(r.task)
        return (
          <span style={{ fontSize: 12, fontWeight: 500, color: rateColor(rate) }}>
            {rate.toFixed(1)}%
          </span>
        )
      },
    },
    {
      title: '时间',
      key: 'window',
      width: 150,
      align: 'center',
      render: (_v, r) => (
        <div style={{ fontSize: 11 }}>
          {r.task.start_date || r.task.end_date ? (
            <div className="mono" style={{ color: '#1677ff' }}>
              {r.task.start_date ? r.task.start_date.slice(5) : '不限'} ~{' '}
              {r.task.end_date ? r.task.end_date.slice(5) : '不限'}
            </div>
          ) : null}
          <span className="mono">{windowsText(r.task)}</span>
          {r.task.scheduled_at ? (
            <div style={{ fontSize: 10, color: '#8c8c8c' }}>定时 {fmtDT(r.task.scheduled_at)}</div>
          ) : null}
        </div>
      ),
    },
    {
      title: '操作',
      key: 'actions',
      width: 268,
      align: 'right',
      render: (_v, r) => {
        const t = r.task
        return (
          <Space size={0} wrap>
            <Button type="link" size="small" icon={<EyeOutlined />} onClick={() => openDetail(t)}>
              详情
            </Button>
            <Button
              type="link"
              size="small"
              icon={<EditOutlined />}
              onClick={() => void openEdit(t)}
            >
              编辑
            </Button>
            {t.status === 'paused' ? (
              <Button
                type="link"
                size="small"
                style={{ color: '#389e0d' }}
                icon={<UndoOutlined />}
                onClick={() => void resumeTask(t)}
              >
                继续
              </Button>
            ) : t.status !== 'running' ? (
              <Button
                type="link"
                size="small"
                icon={<PlayCircleOutlined />}
                onClick={() => void startTask(t)}
              >
                启动
              </Button>
            ) : (
              <Button
                type="link"
                size="small"
                style={{ color: '#d46b08' }}
                icon={<PauseCircleOutlined />}
                onClick={() => void pauseTask(t)}
              >
                暂停
              </Button>
            )}
            {t.status !== 'finished' && t.status !== 'draft' ? (
              <Button type="link" size="small" icon={<StopOutlined />} onClick={() => stopTask(t)}>
                停止
              </Button>
            ) : null}
            <Button
              type="link"
              size="small"
              danger
              icon={<DeleteOutlined />}
              onClick={() => deleteTask(t)}
            >
              删除
            </Button>
          </Space>
        )
      },
    },
  ]

  const numberColumns: TableProps<CampaignNumber>['columns'] = [
    {
      title: '号码',
      key: 'phone',
      width: 150,
      render: (_v, r) => <span className="mono" style={{ fontSize: 12 }}>{r.phone}</span>,
    },
    {
      title: '姓名',
      key: 'name',
      width: 110,
      render: (_v, r) => <span style={{ fontSize: 12 }}>{r.name || '-'}</span>,
    },
    {
      title: '客户分类',
      key: 'customer_tag',
      width: 100,
      render: (_v, r) => {
        const meta = customerTagMeta(r.customer_tag)
        if (!meta) return <span style={{ color: '#cbd5e1' }}>-</span>
        return <Tag color={meta.color} style={{ marginInlineEnd: 0 }}>{meta.label}</Tag>
      },
    },
    {
      title: '状态',
      key: 'status',
      width: 92,
      align: 'center',
      render: (_v, r) => (
        <Tag color={numColor(r.status)} style={{ marginInlineEnd: 0 }}>
          {numLabel(r.status)}
        </Tag>
      ),
    },
    {
      title: '尝试次数',
      key: 'attempt',
      width: 88,
      align: 'center',
      render: (_v, r) => <span style={{ fontSize: 12, color: '#8c8c8c' }}>{r.attempt || 0}</span>,
    },
    {
      title: '最近结果',
      key: 'last_result',
      render: (_v, r) => (
        <span style={{ fontSize: 11, color: '#8c8c8c' }}>{r.last_result || '-'}</span>
      ),
    },
    {
      title: '通话时长',
      key: 'duration',
      width: 88,
      align: 'center',
      render: (_v, r) => (
        <span className="mono" style={{ fontSize: 11 }}>
          {r.duration_ms > 0 ? `${Math.round(r.duration_ms / 1000)}s` : '-'}
        </span>
      ),
    },
  ]

  const inFlight = detailRuntime ? Number(detailRuntime.in_flight) || 0 : 0
  const dialedLive = detailRuntime
    ? Number(detailRuntime.dialed) || 0
    : detailTask
      ? Number(detailTask.dialed_count) || 0
      : 0
  const successLive = detailPool
    ? Number(detailPool.success) || 0
    : detailTask
      ? Number(detailTask.pool_success) || 0
      : 0
  const failedLive = detailPool
    ? Number(detailPool.failed) || 0
    : detailTask
      ? Number(detailTask.pool_failed) || 0
      : 0

  /* ---------------------------- 视图 ---------------------------- */

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {/* ---------- 统计卡 ---------- */}
      <Row gutter={[12, 12]}>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic title="任务总数" value={total} suffix="个" valueStyle={{ fontSize: 20 }} />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic
              title="运行中"
              value={counts.running}
              valueStyle={{ fontSize: 20, color: '#389e0d' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic
              title="定时待启"
              value={counts.scheduled}
              valueStyle={{ fontSize: 20, color: '#2f54eb' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic
              title="已暂停"
              value={counts.paused}
              valueStyle={{ fontSize: 20, color: '#d46b08' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic
              title="号码总量"
              value={counts.poolTotal}
              valueStyle={{ fontSize: 20, color: '#595959' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic
              title="已发起外呼"
              value={counts.poolSuccess}
              valueStyle={{ fontSize: 20, color: '#1677ff' }}
            />
          </Card>
        </Col>
      </Row>

      {listError ? (
        <Alert
          type="error"
          showIcon
          closable
          message={`读取任务列表失败：${listError}`}
          onClose={() => setListError('')}
        />
      ) : null}

      {/* ---------- 列表 ---------- */}
      <Card size="small">
        <Tabs
          activeKey={status}
          size="small"
          items={STATUS_TABS}
          onChange={(k) => {
            setStatus(k)
            setPage(1)
          }}
          tabBarStyle={{ marginBottom: 8 }}
        />

        <Space wrap style={{ marginBottom: 10 }}>
          <Input.Search
            allowClear
            placeholder="搜索任务名 / ID"
            style={{ width: 240 }}
            value={keywordInput}
            onChange={(e) => setKeywordInput(e.target.value)}
            onSearch={(v) => {
              setKeyword(v.trim())
              setPage(1)
            }}
            enterButton="查询"
          />
          <Button icon={<ReloadOutlined />} loading={refreshing} onClick={() => void reload()}>
            刷新
          </Button>
          <Button icon={<SettingOutlined />} onClick={openSettings}>
            频次设置
          </Button>
          <Button type="primary" icon={<PlusOutlined />} onClick={openCreate}>
            新建外呼任务
          </Button>
          {options.outbound_app ? (
            <Typography.Text type="secondary" className="mono" style={{ fontSize: 11 }}>
              外呼 app：{options.outbound_app}
            </Typography.Text>
          ) : null}
        </Space>

        <Table<TaskListItem>
          rowKey={(r) => r.task.campaign_id}
          size="small"
          loading={loading}
          columns={taskColumns}
          dataSource={items}
          scroll={{ x: 1400 }}
          locale={{
            emptyText: (
              <Empty
                image={Empty.PRESENTED_IMAGE_SIMPLE}
                description="暂无外呼任务，点击「新建外呼任务」按向导创建"
              />
            ),
          }}
          pagination={{
            current: page,
            pageSize,
            total,
            size: 'small',
            showSizeChanger: true,
            pageSizeOptions: ['10', '20', '50', '100'],
            showTotal: (t) => `共 ${t} 个任务`,
            onChange: (p, ps) => {
              setPage(p)
              setPageSize(ps)
            },
          }}
        />

        <Typography.Text type="secondary" style={{ fontSize: 11 }}>
          统计口径：任务总数为筛选结果总数，其余指标按当前列表页数据汇总，每 3 秒自动刷新（页面隐藏时暂停）。
        </Typography.Text>
      </Card>

      {/* ---------- 新建 / 编辑向导 ---------- */}
      <Modal
        title={editingId ? '编辑外呼任务' : '新建外呼任务'}
        open={wizardOpen}
        width={820}
        maskClosable={false}
        onCancel={closeWizard}
        footer={
          <Space>
            <Button onClick={closeWizard}>取消</Button>
            <div style={{ flex: 1 }} />
            {wizardStep > 0 ? (
              <Button onClick={() => setWizardStep((s) => Math.max(0, s - 1))}>上一步</Button>
            ) : null}
            {wizardStep < WIZARD_STEPS.length - 1 ? (
              <Button type="primary" onClick={goNext}>
                下一步
              </Button>
            ) : (
              <Button type="primary" loading={saving} onClick={() => void submitWizard()}>
                {editingId ? '保存' : '创建任务'}
              </Button>
            )}
          </Space>
        }
      >
        <Steps
          current={wizardStep}
          size="small"
          items={WIZARD_STEPS.map((title) => ({ title }))}
          style={{ marginBottom: 18 }}
        />

        {/* 步骤 1：基本信息 */}
        {wizardStep === 0 ? (
          <>
            <Row gutter={12}>
              <Col span={12}>
                <Field label="任务名称" required>
                  <Input
                    value={wf.name}
                    placeholder="如 双十二老客回访"
                    maxLength={64}
                    onChange={(e) => setField('name', e.target.value)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="展示名称" hint="留空则与任务名称一致">
                  <Input
                    value={wf.display_name}
                    placeholder="对外展示的名称"
                    maxLength={64}
                    onChange={(e) => setField('display_name', e.target.value)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field
                  label="并发上限"
                  hint={`同时拨打的最大路数（1-2000）；平台剩余可用 ${options.concurrency?.available ?? '-'} / ${options.concurrency?.platform_max ?? '-'} 路`}
                >
                  <InputNumber
                    style={{ width: '100%' }}
                    min={1}
                    max={2000}
                    value={wf.concurrent_limit}
                    onChange={(v) => setField('concurrent_limit', Number(v) || 1)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="主叫号码 (caller_id)" hint="写入 call_url 的 origination_caller_id_number">
                  <Input
                    value={wf.caller_id}
                    placeholder="如 4001234567"
                    onChange={(e) => setField('caller_id', e.target.value)}
                  />
                </Field>
              </Col>
            </Row>
            <Alert
              type="info"
              showIcon
              style={{ fontSize: 12 }}
              message="外呼链路：nsbcd 发起 INVITE → 接通后由拨号规则把 B 腿桥接到 AI 应用"
              description={
                <span>
                  尾随 app 由服务端环境变量 <span className="mono">AI_OUTBOUND_APP</span> 控制，当前：
                  <span className="mono">{options.outbound_app || '&ai'}</span>
                </span>
              }
            />
          </>
        ) : null}

        {/* 步骤 2：话术与线路 */}
        {wizardStep === 1 ? (
          <>
            <Row gutter={12}>
              <Col span={12}>
                <Field label="话术模板" required hint="来自「话术编排」，建议先用已发布模板">
                  <Select
                    style={{ width: '100%' }}
                    placeholder="— 请选择 —"
                    value={wf.flow_template_id || undefined}
                    onChange={(v) => setField('flow_template_id', Number(v) || 0)}
                    options={options.templates.map((t) => ({
                      value: t.template_id,
                      label: `${t.name} · ${t.status} (${t.node_count} 节点)`,
                    }))}
                    notFoundContent="暂无话术模板，请先到「话术编排」创建"
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="线路组">
                  <Select
                    style={{ width: '100%' }}
                    placeholder="— 租户默认 —"
                    allowClear
                    value={wf.line_group || undefined}
                    onChange={(v) => setField('line_group', v || '')}
                    options={options.line_groups.map((g) => ({ value: g.id, label: g.name }))}
                    notFoundContent="暂无线路组"
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="DNC 黑名单过滤" hint="拨号前过滤 dnc_records">
                  <Switch
                    checked={wf.dnc_enabled}
                    onChange={(v) => setField('dnc_enabled', v)}
                    checkedChildren="已开启"
                    unCheckedChildren="已关闭"
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="语音信箱策略">
                  <Select
                    style={{ width: '100%' }}
                    value={wf.voicemail_strategy}
                    onChange={(v) => setField('voicemail_strategy', v)}
                    options={VOICEMAIL_OPTIONS}
                  />
                </Field>
              </Col>
            </Row>
          </>
        ) : null}

        {/* 步骤 3：号码来源 */}
        {wizardStep === 2 ? (
          <>
            <Field label="从号码组导入">
              <Select
                style={{ width: '100%' }}
                placeholder="— 不导入 —"
                allowClear
                value={wf.number_group_id || undefined}
                onChange={(v) => setField('number_group_id', v || '')}
                options={options.number_groups.map((g) => ({
                  value: g.id,
                  label: `${g.name}（待拨 ${g.ready || 0} / 共 ${g.total || 0}）`,
                }))}
                notFoundContent="暂无号码组，请先到「号码管理」创建"
              />
            </Field>
            {!editingId ? (
              <Field label="立即导入">
                <Switch
                  checked={wf.import_group_now}
                  onChange={(v) => setField('import_group_now', v)}
                  checkedChildren="保存后立即导入"
                  unCheckedChildren="稍后导入"
                />
              </Field>
            ) : (
              <Alert
                type="info"
                showIcon
                style={{ marginBottom: 12, fontSize: 12 }}
                message="编辑模式下不支持追加导入，请在任务详情的号码池中导入号码"
              />
            )}
            {!editingId ? (
              <Field label="或手工粘贴号码（每行 号码[,姓名]）" hint="与号码组导入可叠加；重复号码自动跳过">
                <Input.TextArea
                  rows={7}
                  className="mono"
                  placeholder={'13800138000,张三\n13900139000,李四'}
                  value={wf.csv}
                  onChange={(e) => setField('csv', e.target.value)}
                />
              </Field>
            ) : null}
          </>
        ) : null}

        {/* 步骤 4：调度与重试 */}
        {wizardStep === 3 ? (
          <>
            <Row gutter={12}>
              <Col span={24}>
                <Field
                  label="整体区间（哪几天呼）"
                  hint="留空 = 不限日期（启动即拨，直到号码拨完或手工停止）；到结束日期当天最后一个时段结束即自动收尾"
                >
                  <DatePicker.RangePicker
                    style={{ width: '100%' }}
                    format="YYYY-MM-DD"
                    value={wf.date_range}
                    onChange={(v) => {
                      if (v && v[0] && v[1]) setField('date_range', [v[0], v[1]])
                      else setField('date_range', null)
                    }}
                    placeholder={['起始日期', '结束日期（含当天）']}
                  />
                </Field>
              </Col>
              <Col span={24}>
                <Field
                  label="允许拨打时段"
                  hint="可配置多段，段与段之间即休息时间（如上午 09:00-12:00、下午 13:00-18:00）；全部留空表示全天可拨"
                >
                  <Space direction="vertical" size={6} style={{ width: '100%' }}>
                    {wf.time_windows.length === 0 ? (
                      <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                        未配置时段：全天可拨
                      </Typography.Text>
                    ) : null}
                    {wf.time_windows.map((w, i) => (
                      <Space key={i} size={8} wrap>
                        <TimePicker
                          style={{ width: 132 }}
                          format="HH:mm"
                          value={w.start}
                          onChange={(v) => patchWindow(i, 'start', v)}
                          placeholder="开始"
                        />
                        <span style={{ color: '#94a3b8' }}>—</span>
                        <TimePicker
                          style={{ width: 132 }}
                          format="HH:mm"
                          value={w.end}
                          onChange={(v) => patchWindow(i, 'end', v)}
                          placeholder="结束"
                        />
                        <Button
                          size="small"
                          danger
                          type="text"
                          icon={<DeleteOutlined />}
                          onClick={() => removeWindow(i)}
                        />
                      </Space>
                    ))}
                    <Button
                      size="small"
                      icon={<PlusOutlined />}
                      onClick={addWindow}
                      disabled={wf.time_windows.length >= 8}
                    >
                      新增时段
                    </Button>
                  </Space>
                </Field>
              </Col>
              <Col span={12}>
                <Field label="定时启动（可选）" hint="填写后任务进入 scheduled，到点自动启动（服务端 15s 轮询）">
                  <DatePicker
                    style={{ width: '100%' }}
                    showTime={{ format: 'HH:mm' }}
                    format="YYYY-MM-DD HH:mm"
                    value={wf.scheduled_at}
                    onChange={(v) => setField('scheduled_at', v)}
                    placeholder="不填则创建后为草稿"
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field label="失败重试次数" hint="0 表示不重试">
                  <InputNumber
                    style={{ width: '100%' }}
                    min={0}
                    max={10}
                    value={wf.retry_max_attempts}
                    onChange={(v) => setField('retry_max_attempts', Number(v) || 0)}
                  />
                </Field>
                <Field label="重试间隔（分钟，逗号分隔）">
                  <Input
                    className="mono"
                    placeholder="5,30,120"
                    value={wf.retry_intervals_min}
                    onChange={(e) => setField('retry_intervals_min', e.target.value)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field
                  label="频次控制（天）"
                  hint="同一号码 N 天内被其它任务拨过则跳过，0 = 不限制（防骚扰）"
                >
                  <InputNumber
                    style={{ width: '100%' }}
                    min={0}
                    max={365}
                    value={wf.dedup_days}
                    onChange={(v) => setField('dedup_days', Number(v) || 0)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field
                  label="主叫号码池（可选）"
                  hint="每行一个号码，按顺序轮换，降低单号被标记风险；留空用上方主叫号码"
                >
                  <Input.TextArea
                    rows={3}
                    className="mono"
                    placeholder={'4001234567\n4001234568'}
                    value={wf.caller_pool_text}
                    onChange={(e) => setField('caller_pool_text', e.target.value)}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field
                  label="单号码每日呼叫上限"
                  hint="同一号码本平台每天最多被拨打几次（含重试），留空用平台默认值"
                >
                  <InputNumber
                    style={{ width: '100%' }}
                    min={0}
                    max={50}
                    value={wf.daily_call_limit}
                    placeholder="留空 = 平台默认（默认 1 次/天）"
                    onChange={(v) => setField('daily_call_limit', v == null ? null : Number(v))}
                  />
                </Field>
              </Col>
              <Col span={12}>
                <Field
                  label="明确拒绝自动加黑"
                  hint="客户在通话中明确拒绝时，自动把号码加入 DNC 名单，后续任务不再拨打"
                >
                  <Switch
                    checked={wf.dnc_on_refuse}
                    onChange={(v) => setField('dnc_on_refuse', v)}
                  />
                </Field>
              </Col>
            </Row>
            <Alert
              type="info"
              showIcon
              style={{ fontSize: 12 }}
              message="创建后任务处于 draft（或 scheduled）"
              description="点击「启动」才会真正开始拨号；号码池为空时无法启动，请先导入号码。"
            />
          </>
        ) : null}
      </Modal>

      {/* ---------- 频次设置（租户级，网页配置） ---------- */}
      <Modal
        open={settingsOpen}
        onCancel={() => setSettingsOpen(false)}
        onOk={() => void saveSettings()}
        confirmLoading={settingsSaving}
        title="频次设置"
        okText="保存"
        cancelText="取消"
        width={460}
      >
        <Space direction="vertical" size={14} style={{ width: '100%', paddingTop: 8 }}>
          <div>
            <div style={{ fontSize: 13, marginBottom: 6 }}>单号码每日呼叫上限</div>
            <InputNumber
              style={{ width: '100%' }}
              min={0}
              max={50}
              value={settingsForm.daily_call_limit}
              onChange={(v) =>
                setSettingsForm((prev) => ({ ...prev, daily_call_limit: Number(v) || 0 }))
              }
            />
            <div style={{ fontSize: 11, color: '#8c8c8c', marginTop: 4 }}>
              同一号码在本平台每天最多被拨打几次（含重试）；0 = 不限制。任务里显式填了上限时以任务为准。
            </div>
          </div>
          <div>
            <div style={{ fontSize: 13, marginBottom: 6 }}>新建任务默认去重天数</div>
            <InputNumber
              style={{ width: '100%' }}
              min={0}
              max={365}
              value={settingsForm.default_dedup_days}
              onChange={(v) =>
                setSettingsForm((prev) => ({ ...prev, default_dedup_days: Number(v) || 0 }))
              }
            />
            <div style={{ fontSize: 11, color: '#8c8c8c', marginTop: 4 }}>
              仅用于新建任务时预填“频次控制（天）”，不会改动已有任务。
            </div>
          </div>
          <Alert
            type="info"
            showIcon
            style={{ fontSize: 12 }}
            message="对运行中的任务不追溯"
            description="已启动的任务沿用启动时的策略，保存后请暂停再启动任务生效。"
          />
        </Space>
      </Modal>

      {/* ---------- 详情抽屉 ---------- */}
      <Drawer
        open={detailOpen}
        onClose={closeDetail}
        width={880}
        title={
          <Space size={6} wrap>
            <span style={{ fontWeight: 600 }}>
              {detailTask ? detailTask.display_name || detailTask.name : '任务详情'}
            </span>
            {detailTask ? (
              <Tag color={statusColor(detailTask.status)}>{statusLabel(detailTask.status)}</Tag>
            ) : null}
            {detailTask ? (
              <Typography.Text type="secondary" className="mono" style={{ fontSize: 11 }}>
                {detailTask.campaign_id}
              </Typography.Text>
            ) : null}
          </Space>
        }
        extra={
          detailTask ? (
            <Space size={6}>
              {detailTask.status === 'paused' ? (
                <Button
                  size="small"
                  type="primary"
                  icon={<UndoOutlined />}
                  onClick={() => void resumeTask(detailTask)}
                >
                  继续
                </Button>
              ) : detailTask.status !== 'running' ? (
                <Button
                  size="small"
                  type="primary"
                  icon={<PlayCircleOutlined />}
                  onClick={() => void startTask(detailTask)}
                >
                  启动
                </Button>
              ) : (
                <Button
                  size="small"
                  style={{ background: '#d46b08', color: '#fff', borderColor: '#d46b08' }}
                  icon={<PauseCircleOutlined />}
                  onClick={() => void pauseTask(detailTask)}
                >
                  暂停
                </Button>
              )}
            </Space>
          ) : null
        }
      >
        {/* 实时指标 */}
        <Row gutter={8} style={{ textAlign: 'center', marginBottom: 8 }}>
          <Col span={6}>
            <Statistic
              title="在途"
              value={inFlight}
              valueStyle={{ fontSize: 18, color: '#d46b08' }}
            />
          </Col>
          <Col span={6}>
            <Statistic
              title="已拨"
              value={dialedLive}
              valueStyle={{ fontSize: 18, color: '#1677ff' }}
            />
          </Col>
          <Col span={6}>
            <Statistic
              title="成功"
              value={successLive}
              valueStyle={{ fontSize: 18, color: '#389e0d' }}
            />
          </Col>
          <Col span={6}>
            <Statistic
              title="失败/未接"
              value={failedLive}
              valueStyle={{ fontSize: 18, color: '#ff4d4f' }}
            />
          </Col>
        </Row>

        {/* 通话质量与意向分布（话单回写结果） */}
        <Row gutter={8} style={{ marginBottom: 10, fontSize: 12 }}>
          <Col span={8}>
            <span style={{ color: '#64748b' }}>平均通话时长：</span>
            <span className="mono">
              {detailPool && Number(detailPool.avg_duration_ms) > 0
                ? `${Math.round(Number(detailPool.avg_duration_ms) / 1000)} 秒`
                : '—'}
            </span>
            <span style={{ color: '#94a3b8', marginLeft: 8 }}>
              已接通 {detailPool ? Number(detailPool.answered) || 0 : 0} / 明确拒绝{' '}
              {detailPool ? Number(detailPool.refused) || 0 : 0} / 跳过{' '}
              {detailPool ? Number(detailPool.skipped) || 0 : 0}
            </span>
          </Col>
          <Col span={16} style={{ textAlign: 'right' }}>
            <span style={{ color: '#64748b', marginRight: 6 }}>意向分布：</span>
            {(['A', 'B', 'C', 'D', 'E'] as const).map((k) => {
              const v = detailPool ? Number(detailPool[`intent_${k.toLowerCase()}` as keyof CampaignPoolStats]) || 0 : 0
              return (
                <Tag key={k} color={v > 0 ? 'green' : 'default'} style={{ marginInlineEnd: 4 }}>
                  {k} {v}
                </Tag>
              )
            })}
          </Col>
        </Row>

        {detailRuntime && detailRuntime.last_error ? (
          <Alert
            type="error"
            showIcon
            style={{ marginBottom: 8, fontSize: 12 }}
            message="最近错误"
            description={
              <span className="mono" style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all' }}>
                {detailRuntime.last_error}
              </span>
            }
          />
        ) : null}

        <Tabs
          activeKey={numStatus}
          size="small"
          items={POOL_TABS}
          onChange={(k) => {
            setNumStatus(k)
            setNumPage(1)
          }}
          tabBarStyle={{ marginBottom: 8 }}
        />

        <Space wrap style={{ marginBottom: 10 }}>
          <Select
            allowClear
            style={{ width: 150 }}
            placeholder="客户分类"
            value={numTag || undefined}
            onChange={(v) => {
              setNumTag(v || '')
              setNumPage(1)
            }}
            options={CUSTOMER_TAG_OPTIONS}
          />
          <Input.Search
            allowClear
            placeholder="号码 / 姓名"
            style={{ width: 180 }}
            value={numKeywordInput}
            onChange={(e) => setNumKeywordInput(e.target.value)}
            onSearch={(v) => {
              setNumKeyword(v.trim())
              setNumPage(1)
            }}
          />
          <Select
            style={{ width: 220 }}
            placeholder="选择号码组"
            value={importGroupId || undefined}
            onChange={(v) => setImportGroupId(v || '')}
            options={options.number_groups.map((g) => ({
              value: g.id,
              label: `${g.name}（待拨 ${g.ready || 0} / 共 ${g.total || 0}）`,
            }))}
            notFoundContent="暂无号码组"
          />
          <Button
            type="primary"
            size="small"
            icon={<ImportOutlined />}
            onClick={() => void importGroupToDetail()}
          >
            从号码组导入
          </Button>
          <Button size="small" icon={<UndoOutlined />} onClick={resetPool}>
            重置号码池
          </Button>
        </Space>

        <Table<CampaignNumber>
          rowKey={(r) => String(r.record_id)}
          size="small"
          loading={numLoading}
          columns={numberColumns}
          dataSource={numbers}
          locale={{
            emptyText: (
              <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="号码池为空，请先导入号码" />
            ),
          }}
          pagination={{
            current: numPage,
            pageSize: numPageSize,
            total: numTotal,
            size: 'small',
            showSizeChanger: true,
            pageSizeOptions: ['20', '50', '100'],
            showTotal: (t) => `共 ${t} 个号码`,
            onChange: (p, ps) => {
              setNumPage(p)
              setNumPageSize(ps)
            },
          }}
        />
      </Drawer>
    </Space>
  )
}
