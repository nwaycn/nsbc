import { useCallback, useEffect, useMemo, useState, type ReactNode } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Col,
  Drawer,
  Empty,
  Form,
  Input,
  InputNumber,
  Modal,
  Row,
  Select,
  Space,
  Switch,
  Table,
  Tabs,
  Tag,
  Typography,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  CheckCircleOutlined,
  EditOutlined,
  PlusOutlined,
  ReloadOutlined,
  RobotOutlined,
  SaveOutlined,
  SearchOutlined,
} from '@ant-design/icons'
import { api, dbBase, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/**
 * 质量监控 —— 三块内容：
 *  1. 安全配置：GET/PUT /tenants/{tid}/safety（租户 YAML 里的 safety 段，全量覆盖）
 *  2. 边界事件：boundary_events 表的分页列表 + 新建/编辑
 *  3. 坏例闭环：GET /badcases 聚合 → POST /badcases/suggest → POST /badcases/approve
 *
 * 注意：安全配置的 JSON 字段名是 Go 结构体字段名（PascalCase），
 * 服务端结构体没有 json tag，PUT 全量覆盖，所以必须原样回写整个对象。
 */

/* ------------------------------------------------------------------ */
/* 安全配置模型（tenant.SafetyConfig）                                 */
/* ------------------------------------------------------------------ */

interface BlockedPhrase {
  ID: string
  Pattern: string
  MatchTarget: string
  Action: string
  Dest: string
  Reply: string
  LogTag: string
}

interface PromisePattern {
  ID: string
  Pattern: string
  Severity: string
  Action: string
  Example: string
}

interface ProhibitedTopic {
  Category: string
  Keywords: string[]
}

interface LLMGuardrail {
  Enabled: boolean
  Suffix: string
}

interface SafetyConfig {
  BoundaryMode: string
  BlockedPhrases: BlockedPhrase[]
  ConfidenceThreshold: number
  LowConfidenceAction: string
  LowConfidenceDest: string
  PromiseDetection: boolean
  PromisePatterns: PromisePattern[]
  KnowledgeGate: boolean
  KnowledgeGateAction: string
  KnowledgeGateFallback: string
  ProhibitedTopics: ProhibitedTopic[]
  ProhibitedAction: string
  LLMAuditEnabled: boolean
  SkillBoundaryCheck: boolean
  SkillBoundaryLLMCheck: boolean
  LLMGuardrail: LLMGuardrail
}

const DEFAULT_SAFETY: SafetyConfig = {
  BoundaryMode: 'strict',
  BlockedPhrases: [],
  ConfidenceThreshold: 0.6,
  LowConfidenceAction: 'fallback',
  LowConfidenceDest: '',
  PromiseDetection: true,
  PromisePatterns: [],
  KnowledgeGate: false,
  KnowledgeGateAction: 'fallback',
  KnowledgeGateFallback: '',
  ProhibitedTopics: [],
  ProhibitedAction: 'reject',
  LLMAuditEnabled: false,
  SkillBoundaryCheck: true,
  SkillBoundaryLLMCheck: false,
  LLMGuardrail: { Enabled: false, Suffix: '' },
}

const BOUNDARY_MODE_OPTIONS = [
  { value: 'strict', label: 'strict · 严格拦截' },
  { value: 'loose', label: 'loose · 宽松（仅记录）' },
  { value: 'disabled', label: 'disabled · 关闭边界检查' },
]

const ACTION_OPTIONS = [
  { value: 'reject', label: 'reject · 拒绝并走兜底' },
  { value: 'fallback', label: 'fallback · 兜底话术' },
  { value: 'transfer', label: 'transfer · 转人工' },
  { value: 'redirect', label: 'redirect · 引导话题' },
  { value: 'flag', label: 'flag · 仅标记' },
  { value: 'accept', label: 'accept · 放行' },
]

const MATCH_TARGET_OPTIONS = [
  { value: 'reply', label: 'reply · 仅 AI 回复' },
  { value: 'transcript', label: 'transcript · 仅客户话术' },
  { value: 'both', label: 'both · 双方' },
]

const SEVERITY_OPTIONS = [
  { value: 'low', label: 'low · 低' },
  { value: 'medium', label: 'medium · 中' },
  { value: 'high', label: 'high · 高' },
  { value: 'critical', label: 'critical · 危急' },
]

/** 边界事件表（boundary_events）里实际会写入的类型，兼容旧页面的自定义分类 */
const BOUNDARY_TYPE_OPTIONS = [
  { value: 'blocked_phrase', label: 'blocked_phrase · 敏感词' },
  { value: 'prohibited_prompt', label: 'prohibited_prompt · 禁止提示词' },
  { value: 'promise', label: 'promise · 违规承诺' },
  { value: 'knowledge_gate', label: 'knowledge_gate · 知识门禁' },
  { value: 'pii_leak', label: 'pii_leak · 隐私泄露' },
  { value: 'transfer', label: 'transfer · 转人工' },
  { value: 'complaint', label: 'complaint · 投诉' },
  { value: 'custom', label: 'custom · 自定义' },
]

const SEVERITY_COLOR: Record<string, string> = {
  low: 'blue',
  medium: 'gold',
  high: 'orange',
  critical: 'red',
}

/* ------------------------------------------------------------------ */
/* 边界事件 / 坏例模型                                                 */
/* ------------------------------------------------------------------ */

interface BoundaryRow {
  event_id: number
  session_id: string
  tenant_id?: string
  call_id: string
  boundary_type: string
  severity?: string | null
  details?: Record<string, unknown> | null
  action?: string | null
  action_dest?: string | null
  original_text?: string | null
  safe_text?: string | null
  rule_id?: string | null
  created_at?: string | null
}

interface BoundaryForm {
  session_id: string
  call_id: string
  boundary_type: string
  severity: string
  action: string
  action_dest: string
  rule_id: string
  original_text: string
  safe_text: string
  details_json: string
}

interface BadcaseAggregate {
  boundary_type: string
  action: string
  count: number
  sample_text: string
  sample_reason: string
}

interface BadcaseListResp {
  items?: BadcaseAggregate[] | null
  since?: string
  count?: number
  note?: string
}

interface ApproveForm {
  approve_action: string
  pattern: string
  reply: string
  match_target: string
  content: string
}

/* ------------------------------------------------------------------ */
/* 工具函数                                                            */
/* ------------------------------------------------------------------ */

function errText(e: unknown): string {
  if (e instanceof Error) return e.message
  if (typeof e === 'string') return e
  return String(e)
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

function arr<T>(value: T[] | null | undefined): T[] {
  return Array.isArray(value) ? value : []
}

/** 服务端可能返回 null 数组 / 缺字段，统一补全为完整结构 */
function normalizeSafety(raw: Partial<SafetyConfig> | null | undefined): SafetyConfig {
  const guardrail = raw?.LLMGuardrail
  return {
    BoundaryMode: raw?.BoundaryMode || DEFAULT_SAFETY.BoundaryMode,
    BlockedPhrases: arr(raw?.BlockedPhrases).map((p) => ({
      ID: p.ID || '',
      Pattern: p.Pattern || '',
      MatchTarget: p.MatchTarget || 'reply',
      Action: p.Action || 'reject',
      Dest: p.Dest || '',
      Reply: p.Reply || '',
      LogTag: p.LogTag || '',
    })),
    ConfidenceThreshold:
      typeof raw?.ConfidenceThreshold === 'number'
        ? raw.ConfidenceThreshold
        : DEFAULT_SAFETY.ConfidenceThreshold,
    LowConfidenceAction: raw?.LowConfidenceAction || DEFAULT_SAFETY.LowConfidenceAction,
    LowConfidenceDest: raw?.LowConfidenceDest || '',
    PromiseDetection: typeof raw?.PromiseDetection === 'boolean' ? raw.PromiseDetection : true,
    PromisePatterns: arr(raw?.PromisePatterns).map((p) => ({
      ID: p.ID || '',
      Pattern: p.Pattern || '',
      Severity: p.Severity || 'high',
      Action: p.Action || 'reject',
      Example: p.Example || '',
    })),
    KnowledgeGate: typeof raw?.KnowledgeGate === 'boolean' ? raw.KnowledgeGate : false,
    KnowledgeGateAction: raw?.KnowledgeGateAction || 'fallback',
    KnowledgeGateFallback: raw?.KnowledgeGateFallback || '',
    ProhibitedTopics: arr(raw?.ProhibitedTopics).map((t) => ({
      Category: t.Category || '',
      Keywords: arr(t.Keywords),
    })),
    ProhibitedAction: raw?.ProhibitedAction || 'reject',
    LLMAuditEnabled: typeof raw?.LLMAuditEnabled === 'boolean' ? raw.LLMAuditEnabled : false,
    SkillBoundaryCheck: typeof raw?.SkillBoundaryCheck === 'boolean' ? raw.SkillBoundaryCheck : true,
    SkillBoundaryLLMCheck:
      typeof raw?.SkillBoundaryLLMCheck === 'boolean' ? raw.SkillBoundaryLLMCheck : false,
    LLMGuardrail: {
      Enabled: typeof guardrail?.Enabled === 'boolean' ? guardrail.Enabled : false,
      Suffix: guardrail?.Suffix || '',
    },
  }
}

/** boundary_events.details 是 JSONB，界面上用 JSON 文本框编辑 */
function parseDetails(text: string): { ok: true; value: Record<string, unknown> } | { ok: false; error: string } {
  const trimmed = text.trim()
  if (!trimmed) return { ok: true, value: {} }
  try {
    const parsed: unknown = JSON.parse(trimmed)
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
      return { ok: false, error: 'details 必须是 JSON 对象，例如 {"pattern":"退款"}' }
    }
    return { ok: true, value: parsed as Record<string, unknown> }
  } catch (e) {
    return { ok: false, error: errText(e) }
  }
}

function Field(props: { label: string; hint?: string; children: ReactNode }) {
  return (
    <div style={{ marginBottom: 12 }}>
      <div style={{ fontSize: 12, color: '#64748b', marginBottom: 4 }}>{props.label}</div>
      {props.children}
      {props.hint ? <div style={{ fontSize: 11, color: '#94a3b8', marginTop: 3 }}>{props.hint}</div> : null}
    </div>
  )
}

const TAB_ITEMS = [
  { key: 'config', label: '安全配置' },
  { key: 'boundary', label: '边界事件' },
  { key: 'badcase', label: '坏例闭环' },
]

const SINCE_OPTIONS = [
  { value: '1h', label: '最近 1 小时' },
  { value: '24h', label: '最近 24 小时' },
  { value: '168h', label: '最近 7 天' },
]

/* ------------------------------------------------------------------ */
/* 页面                                                                */
/* ------------------------------------------------------------------ */

export default function Safety() {
  const { message, modal } = App.useApp()
  const tenantId = useTenantId()
  const dbase = tenantId ? dbBase(tenantId) : ''
  const tbase = tenantId ? tenantBase(tenantId) : ''

  const [tab, setTab] = useState('config')

  /* ---------------- 安全配置 ---------------- */
  const [safety, setSafety] = useState<SafetyConfig>(DEFAULT_SAFETY)
  const [safetyLoading, setSafetyLoading] = useState(false)
  const [safetySaving, setSafetySaving] = useState(false)
  const [safetyErr, setSafetyErr] = useState('')

  /* ---------------- 边界事件 ---------------- */
  const [boundaries, setBoundaries] = useState<BoundaryRow[]>([])
  const [boundaryTotal, setBoundaryTotal] = useState(0)
  const [boundaryPage, setBoundaryPage] = useState(1)
  const [boundaryPageSize, setBoundaryPageSize] = useState(20)
  const [boundaryLoading, setBoundaryLoading] = useState(false)
  const [boundaryErr, setBoundaryErr] = useState('')
  const [boundaryOpen, setBoundaryOpen] = useState(false)
  const [boundaryEditing, setBoundaryEditing] = useState<BoundaryRow | null>(null)
  const [boundarySaving, setBoundarySaving] = useState(false)
  const [boundaryForm] = Form.useForm<BoundaryForm>()
  /** 边界事件关键词过滤（类型 / 会话 / 文本 / 规则） */
  const [boundarySearch, setBoundarySearch] = useState('')

  /* ---------------- 坏例 ---------------- */
  const [since, setSince] = useState('24h')
  const [aggregates, setAggregates] = useState<BadcaseAggregate[]>([])
  const [badcaseNote, setBadcaseNote] = useState('')
  const [badcaseLoading, setBadcaseLoading] = useState(false)
  const [badcaseErr, setBadcaseErr] = useState('')
  const [suggestingKey, setSuggestingKey] = useState('')
  const [suggestion, setSuggestion] = useState<{
    boundaryType: string
    samples: string[]
    raw: string
  } | null>(null)
  const [approveOpen, setApproveOpen] = useState(false)
  const [approveSaving, setApproveSaving] = useState(false)
  const [approveForm] = Form.useForm<ApproveForm>()

  /* ---------------------------- 安全配置加载/保存 ---------------------------- */

  const loadSafety = useCallback(async () => {
    if (!tbase) return
    setSafetyLoading(true)
    try {
      const res = await api.get<Partial<SafetyConfig> | null>(`${tbase}/safety`)
      setSafety(normalizeSafety(res))
      setSafetyErr('')
    } catch (e) {
      setSafetyErr(errText(e))
    } finally {
      setSafetyLoading(false)
    }
  }, [tbase])

  useEffect(() => {
    void loadSafety()
  }, [loadSafety])

  const patchSafety = (patch: Partial<SafetyConfig>) => setSafety((prev) => ({ ...prev, ...patch }))

  const patchPhrase = (index: number, patch: Partial<BlockedPhrase>) =>
    setSafety((prev) => ({
      ...prev,
      BlockedPhrases: prev.BlockedPhrases.map((p, i) => (i === index ? { ...p, ...patch } : p)),
    }))

  const patchPromise = (index: number, patch: Partial<PromisePattern>) =>
    setSafety((prev) => ({
      ...prev,
      PromisePatterns: prev.PromisePatterns.map((p, i) => (i === index ? { ...p, ...patch } : p)),
    }))

  const patchTopic = (index: number, patch: Partial<ProhibitedTopic>) =>
    setSafety((prev) => ({
      ...prev,
      ProhibitedTopics: prev.ProhibitedTopics.map((t, i) => (i === index ? { ...t, ...patch } : t)),
    }))

  const saveSafety = async () => {
    if (!tbase) return
    setSafetySaving(true)
    try {
      const res = await api.put<Partial<SafetyConfig>>(`${tbase}/safety`, safety)
      setSafety(normalizeSafety(res))
      message.success('安全配置已保存（已写入租户 YAML）')
    } catch (e) {
      message.error(`保存失败：${errText(e)}`)
    } finally {
      setSafetySaving(false)
    }
  }

  /* ---------------------------- 边界事件 ---------------------------- */

  const loadBoundaries = useCallback(async () => {
    if (!dbase) return
    setBoundaryLoading(true)
    try {
      const res = await api.get<PageResult<BoundaryRow>>(
        `${dbase}/boundary-events${qs({
          page: boundaryPage,
          page_size: boundaryPageSize,
          order_by: 'created_at DESC',
        })}`,
      )
      setBoundaries(res.items || [])
      setBoundaryTotal(Number(res.total) || 0)
      setBoundaryErr('')
    } catch (e) {
      setBoundaries([])
      setBoundaryTotal(0)
      setBoundaryErr(errText(e))
    } finally {
      setBoundaryLoading(false)
    }
  }, [dbase, boundaryPage, boundaryPageSize])

  useEffect(() => {
    void loadBoundaries()
  }, [loadBoundaries])

  const openBoundaryCreate = () => {
    setBoundaryEditing(null)
    boundaryForm.resetFields()
    boundaryForm.setFieldsValue({
      session_id: '',
      call_id: '',
      boundary_type: 'blocked_phrase',
      severity: 'medium',
      action: 'reject',
      action_dest: '',
      rule_id: '',
      original_text: '',
      safe_text: '',
      details_json: '{}',
    })
    setBoundaryOpen(true)
  }

  const openBoundaryEdit = (row: BoundaryRow) => {
    setBoundaryEditing(row)
    boundaryForm.resetFields()
    boundaryForm.setFieldsValue({
      session_id: row.session_id || '',
      call_id: row.call_id || '',
      boundary_type: row.boundary_type || 'blocked_phrase',
      severity: row.severity || 'medium',
      action: row.action || 'reject',
      action_dest: row.action_dest || '',
      rule_id: row.rule_id || '',
      original_text: row.original_text || '',
      safe_text: row.safe_text || '',
      details_json: JSON.stringify(row.details || {}, null, 2),
    })
    setBoundaryOpen(true)
  }

  const submitBoundary = async () => {
    if (!dbase) return
    let values: BoundaryForm
    try {
      values = await boundaryForm.validateFields()
    } catch {
      return
    }
    const parsed = parseDetails(values.details_json)
    if (!parsed.ok) {
      message.error(`details JSON 解析失败：${parsed.error}`)
      return
    }
    // PUT 是全量覆盖：未在表单里的列原样回写
    const payload: Record<string, unknown> = {
      ...(boundaryEditing || {}),
      session_id: values.session_id.trim(),
      call_id: values.call_id.trim(),
      boundary_type: values.boundary_type,
      severity: values.severity,
      action: values.action,
      action_dest: values.action_dest.trim(),
      rule_id: values.rule_id.trim(),
      original_text: values.original_text,
      safe_text: values.safe_text,
      details: parsed.value,
    }

    setBoundarySaving(true)
    try {
      if (boundaryEditing) {
        await api.put(`${dbase}/boundary-events/${boundaryEditing.event_id}`, payload)
        message.success('边界事件已保存')
      } else {
        await api.post(`${dbase}/boundary-events`, payload)
        message.success('边界事件已创建')
      }
      setBoundaryOpen(false)
      setBoundaryEditing(null)
      await loadBoundaries()
    } catch (e) {
      message.error(`${boundaryEditing ? '保存' : '创建'}失败：${errText(e)}`)
    } finally {
      setBoundarySaving(false)
    }
  }

  /* ---------------------------- 坏例闭环 ---------------------------- */

  const loadAggregates = useCallback(async () => {
    if (!tbase) return
    setBadcaseLoading(true)
    try {
      const res = await api.get<BadcaseListResp>(`${tbase}/badcases${qs({ since })}`)
      setAggregates(res.items || [])
      setBadcaseNote(res.note || '')
      setBadcaseErr('')
    } catch (e) {
      setAggregates([])
      setBadcaseErr(errText(e))
    } finally {
      setBadcaseLoading(false)
    }
  }, [tbase, since])

  useEffect(() => {
    if (tab !== 'badcase') return
    void loadAggregates()
  }, [tab, loadAggregates])

  const rowKey = (row: BadcaseAggregate) => `${row.boundary_type}::${row.action}`

  const suggest = async (row: BadcaseAggregate) => {
    if (!tbase) return
    setSuggestingKey(rowKey(row))
    try {
      const samples = row.sample_text ? [row.sample_text] : []
      const res = await api.post<{ suggestion_raw?: string }>(`${tbase}/badcases/suggest`, {
        boundary_type: row.boundary_type,
        sample_texts: samples,
      })
      setSuggestion({
        boundaryType: row.boundary_type,
        samples,
        raw: res?.suggestion_raw || '（服务端未返回建议内容）',
      })
    } catch (e) {
      modal.error({
        title: 'AI 建议失败',
        width: 560,
        content: (
          <div style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontSize: 12 }}>
            {errText(e)}
          </div>
        ),
      })
    } finally {
      setSuggestingKey('')
    }
  }

  const openApprove = (row: BadcaseAggregate) => {
    approveForm.resetFields()
    approveForm.setFieldsValue({
      approve_action: 'add_blocked_phrase',
      pattern: row.sample_text || '',
      reply: '',
      match_target: 'reply',
      content: '',
    })
    setApproveOpen(true)
  }

  const submitApprove = async () => {
    if (!tbase) return
    let values: ApproveForm
    try {
      values = await approveForm.validateFields()
    } catch {
      return
    }
    setApproveSaving(true)
    try {
      await api.post(`${tbase}/badcases/approve`, {
        approve_action: values.approve_action,
        payload: {
          pattern: values.pattern.trim(),
          reply: values.reply.trim(),
          match_target: values.match_target,
          content: values.content.trim(),
        },
      })
      message.success('已采纳，配置已写入租户 YAML')
      setApproveOpen(false)
      await Promise.all([loadSafety(), loadAggregates()])
    } catch (e) {
      message.error(`采纳失败：${errText(e)}`)
    } finally {
      setApproveSaving(false)
    }
  }

  /* ---------------------------- 列定义 ---------------------------- */

  const phraseColumns: ColumnsType<BlockedPhrase> = [
    {
      title: '规则 ID',
      key: 'ID',
      width: 150,
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.ID}
          placeholder="profanity_v1"
          onChange={(e) => patchPhrase(index, { ID: e.target.value })}
        />
      ),
    },
    {
      title: '匹配模式',
      key: 'Pattern',
      width: 220,
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.Pattern}
          placeholder="脏话|投诉|举报"
          onChange={(e) => patchPhrase(index, { Pattern: e.target.value })}
        />
      ),
    },
    {
      title: '匹配对象',
      key: 'MatchTarget',
      width: 150,
      render: (_v, row, index) => (
        <Select
          size="small"
          style={{ width: '100%' }}
          value={row.MatchTarget}
          options={MATCH_TARGET_OPTIONS}
          onChange={(v) => patchPhrase(index, { MatchTarget: v })}
        />
      ),
    },
    {
      title: '触发动作',
      key: 'Action',
      width: 180,
      render: (_v, row, index) => (
        <Select
          size="small"
          style={{ width: '100%' }}
          value={row.Action}
          options={ACTION_OPTIONS}
          onChange={(v) => patchPhrase(index, { Action: v })}
        />
      ),
    },
    {
      title: '转接目标',
      key: 'Dest',
      width: 130,
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.Dest}
          placeholder="queue-1"
          onChange={(e) => patchPhrase(index, { Dest: e.target.value })}
        />
      ),
    },
    {
      title: '兜底回复',
      key: 'Reply',
      render: (_v, row, index) => (
        <Input
          size="small"
          value={row.Reply}
          placeholder="抱歉，这个问题我无法回答"
          onChange={(e) => patchPhrase(index, { Reply: e.target.value })}
        />
      ),
    },
    {
      title: '日志标签',
      key: 'LogTag',
      width: 120,
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.LogTag}
          onChange={(e) => patchPhrase(index, { LogTag: e.target.value })}
        />
      ),
    },
    {
      title: '操作',
      key: 'op',
      width: 68,
      align: 'right',
      render: (_v, _row, index) => (
        <Button
          type="link"
          size="small"
          danger
          onClick={() =>
            patchSafety({ BlockedPhrases: safety.BlockedPhrases.filter((_, i) => i !== index) })
          }
        >
          删除
        </Button>
      ),
    },
  ]

  const promiseColumns: ColumnsType<PromisePattern> = [
    {
      title: '规则 ID',
      key: 'ID',
      width: 150,
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.ID}
          onChange={(e) => patchPromise(index, { ID: e.target.value })}
        />
      ),
    },
    {
      title: '匹配模式',
      key: 'Pattern',
      render: (_v, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.Pattern}
          placeholder="保证|一定|百分百"
          onChange={(e) => patchPromise(index, { Pattern: e.target.value })}
        />
      ),
    },
    {
      title: '严重度',
      key: 'Severity',
      width: 130,
      render: (_v, row, index) => (
        <Select
          size="small"
          style={{ width: '100%' }}
          value={row.Severity}
          options={[
            { value: 'high', label: 'high · 高' },
            { value: 'low', label: 'low · 低' },
          ]}
          onChange={(v) => patchPromise(index, { Severity: v })}
        />
      ),
    },
    {
      title: '触发动作',
      key: 'Action',
      width: 180,
      render: (_v, row, index) => (
        <Select
          size="small"
          style={{ width: '100%' }}
          value={row.Action}
          options={ACTION_OPTIONS}
          onChange={(v) => patchPromise(index, { Action: v })}
        />
      ),
    },
    {
      title: '示例话术',
      key: 'Example',
      render: (_v, row, index) => (
        <Input
          size="small"
          value={row.Example}
          onChange={(e) => patchPromise(index, { Example: e.target.value })}
        />
      ),
    },
    {
      title: '操作',
      key: 'op',
      width: 68,
      align: 'right',
      render: (_v, _row, index) => (
        <Button
          type="link"
          size="small"
          danger
          onClick={() =>
            patchSafety({ PromisePatterns: safety.PromisePatterns.filter((_, i) => i !== index) })
          }
        >
          删除
        </Button>
      ),
    },
  ]

  const boundaryColumns: ColumnsType<BoundaryRow> = [
    {
      title: '事件 ID',
      dataIndex: 'event_id',
      width: 88,
      render: (v: number) => <span className="mono">{v}</span>,
    },
    {
      title: '类型',
      dataIndex: 'boundary_type',
      width: 150,
      render: (v: string) => <Tag color="volcano">{v || '—'}</Tag>,
    },
    {
      title: '严重度',
      dataIndex: 'severity',
      width: 96,
      align: 'center',
      render: (v: string | null) => (
        <Tag color={SEVERITY_COLOR[v || ''] || 'default'}>{v || '—'}</Tag>
      ),
    },
    {
      title: '动作',
      dataIndex: 'action',
      width: 110,
      render: (v: string | null) => <span style={{ fontSize: 12 }}>{v || '—'}</span>,
    },
    {
      title: '规则',
      dataIndex: 'rule_id',
      width: 130,
      render: (v: string | null) => <span className="mono" style={{ fontSize: 11 }}>{v || '—'}</span>,
    },
    {
      title: '原始文本',
      dataIndex: 'original_text',
      render: (v: string | null) => (
        <span style={{ fontSize: 12 }}>{v || <span className="muted">—</span>}</span>
      ),
    },
    {
      title: '会话',
      dataIndex: 'session_id',
      width: 170,
      render: (v: string) => <span className="mono" style={{ fontSize: 10 }}>{v || '—'}</span>,
    },
    {
      title: '时间',
      dataIndex: 'created_at',
      width: 165,
      render: (v: string | null) => <span className="muted">{fmtTime(v)}</span>,
    },
    {
      title: '操作',
      key: 'op',
      width: 76,
      align: 'right',
      render: (_v, row) => (
        <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openBoundaryEdit(row)}>
          编辑
        </Button>
      ),
    },
  ]

  const badcaseColumns: ColumnsType<BadcaseAggregate> = [
    {
      title: '拦截类型',
      dataIndex: 'boundary_type',
      width: 170,
      render: (v: string) => <Tag color="volcano">{v || '—'}</Tag>,
    },
    {
      title: '动作',
      dataIndex: 'action',
      width: 120,
      render: (v: string) => <span style={{ fontSize: 12 }}>{v || '—'}</span>,
    },
    {
      title: '次数',
      dataIndex: 'count',
      width: 84,
      align: 'center',
      render: (v: number) => <span className="mono" style={{ fontWeight: 600, color: '#cf1322' }}>{v ?? 0}</span>,
    },
    {
      title: '典型文本',
      dataIndex: 'sample_text',
      render: (v: string) => <span style={{ fontSize: 12 }}>{v || <span className="muted">—</span>}</span>,
    },
    {
      title: '触发原因',
      dataIndex: 'sample_reason',
      width: 200,
      render: (v: string) => <span style={{ fontSize: 11, color: '#8c8c8c' }}>{v || '—'}</span>,
    },
    {
      title: '操作',
      key: 'op',
      width: 210,
      align: 'right',
      render: (_v, row) => (
        <Space size={0}>
          <Button
            type="link"
            size="small"
            icon={<RobotOutlined />}
            loading={suggestingKey === rowKey(row)}
            onClick={() => void suggest(row)}
          >
            AI 建议修复
          </Button>
          <Button
            type="link"
            size="small"
            icon={<CheckCircleOutlined />}
            onClick={() => openApprove(row)}
          >
            采纳
          </Button>
        </Space>
      ),
    },
  ]

  /* ---------------------------- 视图 ---------------------------- */

  const configTab = (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {safetyErr ? (
        <Alert
          type="error"
          showIcon
          closable
          message={`读取安全配置失败：${safetyErr}`}
          onClose={() => setSafetyErr('')}
        />
      ) : null}

      <Card
        size="small"
        title="边界策略"
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={safetyLoading} onClick={() => void loadSafety()}>
              重新读取
            </Button>
            <Button
              size="small"
              type="primary"
              icon={<SaveOutlined />}
              loading={safetySaving}
              disabled={!tbase}
              onClick={() => void saveSafety()}
            >
              保存配置
            </Button>
          </Space>
        }
      >
        <Row gutter={12}>
          <Col xs={24} md={8}>
            <Field label="边界模式 (boundary_mode)" hint="strict 严格拦截 / loose 仅记录 / disabled 关闭">
              <Select
                style={{ width: '100%' }}
                value={safety.BoundaryMode}
                options={BOUNDARY_MODE_OPTIONS}
                onChange={(v) => patchSafety({ BoundaryMode: v })}
              />
            </Field>
          </Col>
          <Col xs={24} md={8}>
            <Field label="置信度阈值 (confidence_threshold)" hint="低于阈值的意图走低置信度动作">
              <InputNumber
                style={{ width: '100%' }}
                min={0}
                max={1}
                step={0.05}
                value={safety.ConfidenceThreshold}
                onChange={(v) => patchSafety({ ConfidenceThreshold: Number(v) || 0 })}
              />
            </Field>
          </Col>
          <Col xs={24} md={8}>
            <Field label="低置信度动作">
              <Select
                style={{ width: '100%' }}
                value={safety.LowConfidenceAction}
                options={ACTION_OPTIONS}
                onChange={(v) => patchSafety({ LowConfidenceAction: v })}
              />
            </Field>
          </Col>
          <Col xs={24} md={8}>
            <Field label="低置信度转接目标">
              <Input
                className="mono"
                value={safety.LowConfidenceDest}
                placeholder="agent / supervisor / queue-xxx"
                onChange={(e) => patchSafety({ LowConfidenceDest: e.target.value })}
              />
            </Field>
          </Col>
          <Col xs={24} md={8}>
            <Field label="禁止话题动作">
              <Select
                style={{ width: '100%' }}
                value={safety.ProhibitedAction}
                options={ACTION_OPTIONS}
                onChange={(v) => patchSafety({ ProhibitedAction: v })}
              />
            </Field>
          </Col>
          <Col xs={24} md={4}>
            <Field label="LLM 审计">
              <Switch
                checked={safety.LLMAuditEnabled}
                onChange={(v) => patchSafety({ LLMAuditEnabled: v })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Field>
          </Col>
          <Col xs={24} md={4}>
            <Field label="技能边界检查">
              <Switch
                checked={safety.SkillBoundaryCheck}
                onChange={(v) => patchSafety({ SkillBoundaryCheck: v })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Field>
          </Col>
          <Col xs={24} md={4}>
            <Field label="技能 LLM 复核">
              <Switch
                checked={safety.SkillBoundaryLLMCheck}
                onChange={(v) => patchSafety({ SkillBoundaryLLMCheck: v })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Field>
          </Col>
        </Row>
      </Card>

      <Card
        size="small"
        title="敏感词黑名单 (blocked_phrases)"
        extra={
          <Button
            size="small"
            icon={<PlusOutlined />}
            onClick={() =>
              patchSafety({
                BlockedPhrases: [
                  ...safety.BlockedPhrases,
                  {
                    ID: `rule_${Date.now().toString(36)}`,
                    Pattern: '',
                    MatchTarget: 'reply',
                    Action: 'reject',
                    Dest: '',
                    Reply: '',
                    LogTag: '',
                  },
                ],
              })
            }
          >
            新增敏感词规则
          </Button>
        }
      >
        <Table<BlockedPhrase>
          size="small"
          rowKey={(_row, index) => String(index)}
          columns={phraseColumns}
          dataSource={safety.BlockedPhrases}
          pagination={false}
          scroll={{ x: 1180 }}
          locale={{
            emptyText: (
              <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="暂无敏感词规则，AI 将只依赖默认兜底" />
            ),
          }}
        />
      </Card>

      <Card
        size="small"
        title="违规承诺话术 (promise_patterns)"
        extra={
          <Space size={12}>
            <Space size={6}>
              <span style={{ fontSize: 12, color: '#8c8c8c' }}>承诺检测</span>
              <Switch
                checked={safety.PromiseDetection}
                onChange={(v) => patchSafety({ PromiseDetection: v })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Space>
            <Button
              size="small"
              icon={<PlusOutlined />}
              onClick={() =>
                patchSafety({
                  PromisePatterns: [
                    ...safety.PromisePatterns,
                    {
                      ID: `promise_${Date.now().toString(36)}`,
                      Pattern: '',
                      Severity: 'high',
                      Action: 'reject',
                      Example: '',
                    },
                  ],
                })
              }
            >
              新增承诺规则
            </Button>
          </Space>
        }
      >
        <Table<PromisePattern>
          size="small"
          rowKey={(_row, index) => String(index)}
          columns={promiseColumns}
          dataSource={safety.PromisePatterns}
          pagination={false}
          scroll={{ x: 1000 }}
          locale={{
            emptyText: (
              <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="暂无承诺话术规则" />
            ),
          }}
        />
      </Card>

      <Card
        size="small"
        title="知识门禁 / 禁止话题 / 最终护栏"
        extra={
          <Button
            size="small"
            icon={<PlusOutlined />}
            onClick={() =>
              patchSafety({
                ProhibitedTopics: [...safety.ProhibitedTopics, { Category: '', Keywords: [] }],
              })
            }
          >
            新增禁止话题
          </Button>
        }
      >
        <Row gutter={12}>
          <Col xs={24} md={6}>
            <Field label="知识门禁 (knowledge_gate)" hint="命中未知知识时改为兜底话术">
              <Switch
                checked={safety.KnowledgeGate}
                onChange={(v) => patchSafety({ KnowledgeGate: v })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Field>
          </Col>
          <Col xs={24} md={6}>
            <Field label="知识门禁动作">
              <Select
                style={{ width: '100%' }}
                value={safety.KnowledgeGateAction}
                options={ACTION_OPTIONS}
                onChange={(v) => patchSafety({ KnowledgeGateAction: v })}
              />
            </Field>
          </Col>
          <Col xs={24} md={12}>
            <Field label="知识门禁兜底话术">
              <Input
                value={safety.KnowledgeGateFallback}
                placeholder="抱歉，这个问题我需要再确认后回复您"
                onChange={(e) => patchSafety({ KnowledgeGateFallback: e.target.value })}
              />
            </Field>
          </Col>
        </Row>

        <div style={{ marginTop: 4 }}>
          {safety.ProhibitedTopics.length === 0 ? (
            <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="暂无禁止话题分组" />
          ) : (
            safety.ProhibitedTopics.map((topic, index) => (
              <Row gutter={12} key={index} align="middle" style={{ marginBottom: 8 }}>
                <Col xs={24} md={7}>
                  <Input
                    size="small"
                    value={topic.Category}
                    placeholder="分类，如 political / medical_advice"
                    onChange={(e) => patchTopic(index, { Category: e.target.value })}
                  />
                </Col>
                <Col xs={24} md={15}>
                  <Select
                    size="small"
                    mode="tags"
                    style={{ width: '100%' }}
                    value={topic.Keywords}
                    placeholder="关键词，回车添加"
                    onChange={(v: string[]) => patchTopic(index, { Keywords: v })}
                  />
                </Col>
                <Col xs={24} md={2} style={{ textAlign: 'right' }}>
                  <Button
                    type="link"
                    size="small"
                    danger
                    onClick={() =>
                      patchSafety({
                        ProhibitedTopics: safety.ProhibitedTopics.filter((_, i) => i !== index),
                      })
                    }
                  >
                    删除
                  </Button>
                </Col>
              </Row>
            ))
          )}
        </div>

        <Row gutter={12} style={{ marginTop: 8 }}>
          <Col xs={24} md={6}>
            <Field label="最终护栏 (llm_guardrail)" hint="每次回复末尾追加合规提示">
              <Switch
                checked={safety.LLMGuardrail.Enabled}
                onChange={(v) => patchSafety({ LLMGuardrail: { ...safety.LLMGuardrail, Enabled: v } })}
                checkedChildren="开"
                unCheckedChildren="关"
              />
            </Field>
          </Col>
          <Col xs={24} md={18}>
            <Field label="护栏后缀文本">
              <Input
                value={safety.LLMGuardrail.Suffix}
                placeholder="如需人工服务请回复「转人工」"
                onChange={(e) =>
                  patchSafety({ LLMGuardrail: { ...safety.LLMGuardrail, Suffix: e.target.value } })
                }
              />
            </Field>
          </Col>
        </Row>

        <Typography.Text type="secondary" style={{ fontSize: 11 }}>
          PUT /safety 全量覆盖租户 YAML 的 safety 段，保存前请确认未遗漏既有规则。
        </Typography.Text>
      </Card>
    </Space>
  )

  /** 边界事件：本地关键词过滤 */
  const filteredBoundaries = useMemo(() => {
    const q = boundarySearch.trim().toLowerCase()
    if (!q) return boundaries
    return boundaries.filter((b) =>
      `${b.boundary_type || ''} ${b.session_id || ''} ${b.call_id || ''} ${b.rule_id || ''} ${b.original_text || ''} ${b.safe_text || ''} ${b.action || ''}`
        .toLowerCase()
        .includes(q),
    )
  }, [boundaries, boundarySearch])

  const boundaryTab = (
    <Card
      size="small"
      title="边界事件（boundary_events）"
      extra={
        <Space>
          <Input
            allowClear
            size="small"
            prefix={<SearchOutlined />}
            placeholder="搜索类型 / 会话 / 文本"
            style={{ width: 200 }}
            value={boundarySearch}
            onChange={(e) => setBoundarySearch(e.target.value)}
          />
          <Button size="small" icon={<ReloadOutlined />} loading={boundaryLoading} onClick={() => void loadBoundaries()}>
            刷新
          </Button>
          <Button size="small" type="primary" icon={<PlusOutlined />} disabled={!dbase} onClick={openBoundaryCreate}>
            新建事件
          </Button>
        </Space>
      }
    >
      {boundaryErr ? (
        <Alert
          type="error"
          showIcon
          closable
          style={{ marginBottom: 8 }}
          message={`读取边界事件失败：${boundaryErr}`}
          onClose={() => setBoundaryErr('')}
        />
      ) : null}

      <Table<BoundaryRow>
        size="small"
        rowKey="event_id"
        loading={boundaryLoading}
        columns={boundaryColumns}
        dataSource={filteredBoundaries}
        scroll={{ x: 1400 }}
        locale={{
          emptyText: (
            <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="暂无边界事件记录，AI 通话触发拦截后会写入" />
          ),
        }}
        pagination={{
          current: boundaryPage,
          pageSize: boundaryPageSize,
          total: boundaryTotal,
          size: 'small',
          showSizeChanger: true,
          pageSizeOptions: ['10', '20', '50', '100'],
          showTotal: (t) => `共 ${t} 条边界事件`,
          onChange: (p, ps) => {
            setBoundaryPage(ps === boundaryPageSize ? p : 1)
            setBoundaryPageSize(ps)
          },
        }}
      />
      <Typography.Text type="secondary" style={{ fontSize: 11 }}>
        该表是运行期事件流水（session_id / call_id 为必填外键），规则本身请在「安全配置」里维护。
      </Typography.Text>
    </Card>
  )

  const badcaseTab = (
    <Card
      size="small"
      title="坏例闭环（badcase 学习）"
      extra={
        <Space>
          <Select
            size="small"
            style={{ width: 132 }}
            value={since}
            options={SINCE_OPTIONS}
            onChange={(v) => setSince(v)}
          />
          <Button size="small" icon={<ReloadOutlined />} loading={badcaseLoading} onClick={() => void loadAggregates()}>
            刷新
          </Button>
        </Space>
      }
    >
      {badcaseErr ? (
        <Alert
          type="error"
          showIcon
          closable
          style={{ marginBottom: 8 }}
          message={`读取坏例聚合失败：${badcaseErr}`}
          onClose={() => setBadcaseErr('')}
        />
      ) : null}
      {badcaseNote ? (
        <Alert type="info" showIcon style={{ marginBottom: 8, fontSize: 12 }} message={badcaseNote} />
      ) : null}

      <Table<BadcaseAggregate>
        size="small"
        rowKey={rowKey}
        loading={badcaseLoading}
        columns={badcaseColumns}
        dataSource={aggregates}
        scroll={{ x: 1200 }}
        pagination={false}
        locale={{
          emptyText: (
            <Empty
              image={Empty.PRESENTED_IMAGE_SIMPLE}
              description="该时间窗口内没有边界拦截，无需修复"
            />
          ),
        }}
      />
      <Typography.Text type="secondary" style={{ fontSize: 11 }}>
        流程：AI 建议（/badcases/suggest）→ 人工确认 → 采纳（/badcases/approve）→ 自动写入租户安全配置。
      </Typography.Text>
    </Card>
  )

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {!tenantId ? (
        <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" />
      ) : null}

      <Tabs activeKey={tab} size="small" items={TAB_ITEMS} onChange={setTab} />

      {tab === 'config' ? configTab : null}
      {tab === 'boundary' ? boundaryTab : null}
      {tab === 'badcase' ? badcaseTab : null}

      {/* ---------- 边界事件抽屉 ---------- */}
      <Drawer
        open={boundaryOpen}
        width={620}
        forceRender
        title={boundaryEditing ? `编辑边界事件 #${boundaryEditing.event_id}` : '新建边界事件'}
        onClose={() => setBoundaryOpen(false)}
        extra={
          <Space>
            <Button onClick={() => setBoundaryOpen(false)}>取消</Button>
            <Button type="primary" loading={boundarySaving} onClick={() => void submitBoundary()}>
              {boundaryEditing ? '保存' : '创建'}
            </Button>
          </Space>
        }
      >
        <Form form={boundaryForm} layout="vertical" size="small">
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item
                name="boundary_type"
                label="边界类型"
                rules={[{ required: true, message: '请选择边界类型' }]}
              >
                <Select options={BOUNDARY_TYPE_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="severity" label="严重度">
                <Select options={SEVERITY_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="action" label="触发动作">
                <Select options={ACTION_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="action_dest" label="转接目标">
                <Input className="mono" placeholder="queue-xxx" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="session_id"
                label="会话 ID"
                rules={[{ required: true, message: '请输入已存在的 session_id' }]}
              >
                <Input className="mono" placeholder="sess-xxx" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="call_id"
                label="call_id"
                rules={[{ required: true, message: '请输入 call_id' }]}
              >
                <Input className="mono" placeholder="call-xxx" />
              </Form.Item>
            </Col>
            <Col span={24}>
              <Form.Item name="rule_id" label="规则 ID" extra="对应安全配置里的规则 ID，便于回溯">
                <Input className="mono" placeholder="profanity_v1" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="original_text" label="原始文本">
                <Input.TextArea rows={3} placeholder="客户/坐席原始话术" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="safe_text" label="脱敏后文本">
                <Input.TextArea rows={3} placeholder="交给模型的安全文本" />
              </Form.Item>
            </Col>
            <Col span={24}>
              <Form.Item
                name="details_json"
                label="details（JSONB）"
                extra='JSON 对象，例如 {"pattern":"退款","reason":"命中敏感词"}'
              >
                <Input.TextArea rows={5} className="mono" />
              </Form.Item>
            </Col>
          </Row>
        </Form>
      </Drawer>

      {/* ---------- AI 建议结果 ---------- */}
      <Modal
        open={!!suggestion}
        width={640}
        title={suggestion ? `AI 改进建议 · ${suggestion.boundaryType}` : 'AI 改进建议'}
        onCancel={() => setSuggestion(null)}
        footer={
          <Space>
            <Button onClick={() => setSuggestion(null)}>关闭</Button>
            <Button
              type="primary"
              onClick={() => {
                setSuggestion(null)
                openApprove({
                  boundary_type: suggestion?.boundaryType || '',
                  action: '',
                  count: 0,
                  sample_text: suggestion?.samples[0] || '',
                  sample_reason: '',
                })
              }}
            >
              去采纳
            </Button>
          </Space>
        }
      >
        <div style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-word', fontSize: 12, maxHeight: 420, overflowY: 'auto' }}>
          {suggestion?.raw}
        </div>
      </Modal>

      {/* ---------- 采纳 ---------- */}
      <Modal
        open={approveOpen}
        width={560}
        title="采纳修复建议"
        onCancel={() => setApproveOpen(false)}
        onOk={() => void submitApprove()}
        okText="提交采纳"
        confirmLoading={approveSaving}
        cancelText="取消"
      >
        <Form form={approveForm} layout="vertical" size="small">
          <Form.Item name="approve_action" label="采纳动作" rules={[{ required: true }]}>
            <Select
              options={[
                { value: 'add_blocked_phrase', label: 'add_blocked_phrase · 追加敏感词规则' },
                { value: 'add_knowledge_chunk', label: 'add_knowledge_chunk · 追加知识切片' },
              ]}
            />
          </Form.Item>
          <Form.Item name="pattern" label="匹配模式" extra="add_blocked_phrase 必填，支持 | 分隔多词">
            <Input className="mono" placeholder="退款|投诉|举报" />
          </Form.Item>
          <Form.Item name="match_target" label="匹配对象">
            <Select options={MATCH_TARGET_OPTIONS} />
          </Form.Item>
          <Form.Item name="reply" label="兜底回复">
            <Input placeholder="抱歉，这个问题我无法直接承诺" />
          </Form.Item>
          <Form.Item name="content" label="知识内容" extra="add_knowledge_chunk 必填">
            <Input.TextArea rows={3} placeholder="标准答复内容" />
          </Form.Item>
        </Form>
      </Modal>
    </Space>
  )
}
