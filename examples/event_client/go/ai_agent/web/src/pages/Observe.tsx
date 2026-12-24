import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  Alert,
  Badge,
  Button,
  Card,
  Col,
  Descriptions,
  Empty,
  Input,
  Row,
  Select,
  Space,
  Table,
  Tag,
  Typography,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import { ReloadOutlined, SearchOutlined } from '@ant-design/icons'
import { api, dbBase, getToken, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/**
 * 对话观察 —— 会话列表 + 事件时间线 + 实时 SSE。
 *
 * 实时流与旧页面保持一致：EventSource 不能带 Authorization header，
 * 因此把 token 放在 query 参数里（服务端 /admin/v1/stream/observe 只做存在性校验）。
 */

/* ------------------------------------------------------------------ */
/* 后端返回结构                                                        */
/* ------------------------------------------------------------------ */

/** agent_sessions 行（pg.AgentSession） */
interface SessionRow {
  session_id: string
  tenant_id?: string
  call_id?: string
  scenario_id?: string | null
  direction?: string
  origin_number?: string | null
  destination?: string | null
  line_group?: string | null
  trunk_id?: string | null
  status?: string
  start_at?: string | null
  end_at?: string | null
  duration_ms?: number
  final_intent?: string | null
  badcase?: boolean
  termination_reason?: string | null
  campaign_id?: string | null
}

/** agent_session_events 行（pg.AgentSessionEvent） */
interface SessionEvent {
  event_id: number
  session_id: string
  call_id?: string
  seq?: number
  event_type: string
  leg?: string | null
  data?: Record<string, unknown> | null
  created_at?: string
}

/** SSE 推送体（admin.ObserveEvent） */
interface ObserveEvent {
  table?: string
  action?: string
  data?: Record<string, unknown> | null
  session_id?: string
  timestamp?: string
}

/** GET /sessions/:call_id —— 运行时会话详情 */
interface RuntimeSession {
  session_id?: string
  call_id?: string
  state?: string
  skill?: string
  confidence?: number
  transcript?: string
  rag_used?: boolean
  start_time?: string
  chat_turns?: number
}

/* ------------------------------------------------------------------ */
/* 常量与纯函数                                                        */
/* ------------------------------------------------------------------ */

const STATUS_META: Record<string, { label: string; color: string }> = {
  connected: { label: '通话中', color: 'green' },
  completed: { label: '已完成', color: 'default' },
  transferred: { label: '已转人工', color: 'orange' },
  failed: { label: '失败', color: 'red' },
}

const STATUS_OPTIONS = [
  { value: 'connected', label: '通话中' },
  { value: 'completed', label: '已完成' },
  { value: 'transferred', label: '已转人工' },
  { value: 'failed', label: '失败' },
]

/** 客户说话类事件 */
const USER_EVENTS = ['user_turn', 'asr_done', 'vad_end']
/** AI 说话类事件 */
const AGENT_EVENTS = ['agent_reply', 'llm_done', 'tts_done', 'tts_start']

function statusLabel(value?: string | null): string {
  return (value && STATUS_META[value]?.label) || value || '—'
}

function statusColor(value?: string | null): string {
  return (value && STATUS_META[value]?.color) || 'default'
}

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

function fmtClock(value?: string | null): string {
  if (!value) return '--:--:--'
  const d = new Date(value)
  return Number.isNaN(d.getTime())
    ? String(value)
    : d.toLocaleTimeString('zh-CN', { hour12: false })
}

function fmtDuration(ms?: number | null): string {
  const total = Number(ms) || 0
  if (!total) return '—'
  const s = Math.round(total / 1000)
  if (s < 60) return `${s}s`
  return `${Math.floor(s / 60)}m${s % 60}s`
}

function pickStr(src: Record<string, unknown> | null | undefined, key: string): string {
  const value = src?.[key]
  if (typeof value === 'string') return value
  if (typeof value === 'number' || typeof value === 'boolean') return String(value)
  return ''
}

/** 从事件的 data JSONB 里尽力取出一段可读文本 */
function eventText(ev: SessionEvent): string {
  const d = ev.data
  const candidates = ['text', 'reply', 'asr_text', 'llm_reply', 'content', 'transcript']
  for (const key of candidates) {
    const value = pickStr(d, key)
    if (value.trim()) return value
  }
  return ''
}

type EventRole = 'user' | 'agent' | 'system'

function eventRole(ev: SessionEvent): EventRole {
  if (USER_EVENTS.includes(ev.event_type)) return 'user'
  if (AGENT_EVENTS.includes(ev.event_type)) return 'agent'
  return 'system'
}

/* ------------------------------------------------------------------ */
/* 页面                                                                */
/* ------------------------------------------------------------------ */

export default function Observe() {
  const tenantId = useTenantId()
  const dbase = tenantId ? dbBase(tenantId) : ''
  const tbase = tenantId ? tenantBase(tenantId) : ''

  /* ---------------- 会话列表 ---------------- */
  const [sessions, setSessions] = useState<SessionRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(10)
  const [statusFilter, setStatusFilter] = useState('')
  const [search, setSearch] = useState('')
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')

  /* ---------------- 选中会话 ---------------- */
  const [activeSession, setActiveSession] = useState<SessionRow | null>(null)
  const [events, setEvents] = useState<SessionEvent[]>([])
  const [eventsLoading, setEventsLoading] = useState(false)
  const [eventsErr, setEventsErr] = useState('')
  const [runtime, setRuntime] = useState<RuntimeSession | null>(null)

  /* ---------------- 实时流 / 线路状态 ---------------- */
  const [sseConnected, setSseConnected] = useState(false)
  const [sseLastMsg, setSseLastMsg] = useState('')
  const [lineStatus, setLineStatus] = useState<Record<string, unknown> | null>(null)
  const [activeCount, setActiveCount] = useState<number | null>(null)
  const [lineErr, setLineErr] = useState('')

  /** SSE 回调里要读最新选中会话，但不希望因选会话而重连 */
  const activeSessionRef = useRef<SessionRow | null>(null)
  activeSessionRef.current = activeSession

  /* ---------------------------- 加载 ---------------------------- */

  const loadSessions = useCallback(
    async (silent?: boolean) => {
      if (!dbase) return
      if (!silent) setLoading(true)
      try {
        const res = await api.get<PageResult<SessionRow>>(
          `${dbase}/agent-sessions${qs({ page, page_size: pageSize, order_by: 'start_at DESC' })}`,
        )
        setSessions(res.items || [])
        setTotal(Number(res.total) || 0)
        if (!silent) setErr('')
      } catch (e) {
        if (!silent) {
          setSessions([])
          setTotal(0)
          setErr(errText(e))
        }
      } finally {
        if (!silent) setLoading(false)
      }
    },
    [dbase, page, pageSize],
  )

  useEffect(() => {
    void loadSessions()
  }, [loadSessions])

  /** 列表 10s 轮询兜底（SSE 只补丁单行，翻页总数仍靠轮询） */
  useEffect(() => {
    const timer = window.setInterval(() => {
      if (document.hidden) return
      void loadSessions(true)
    }, 10000)
    return () => window.clearInterval(timer)
  }, [loadSessions])

  const loadLineStatus = useCallback(async () => {
    if (!tbase) return
    try {
      const [line, sess] = await Promise.all([
        api.get<Record<string, unknown>>(`${tbase}/line-status`),
        api.get<{ active?: number }>(`${tbase}/sessions`),
      ])
      setLineStatus(line || {})
      setActiveCount(Number(sess?.active) || 0)
      setLineErr('')
    } catch (e) {
      setLineErr(errText(e))
    }
  }, [tbase])

  useEffect(() => {
    void loadLineStatus()
    const timer = window.setInterval(() => {
      if (document.hidden) return
      void loadLineStatus()
    }, 5000)
    return () => window.clearInterval(timer)
  }, [loadLineStatus])

  /* ---------------------------- 事件时间线 ---------------------------- */

  const loadEvents = useCallback(
    async (session: SessionRow) => {
      if (!dbase) return
      setEventsLoading(true)
      setEventsErr('')
      try {
        // 后端通用 CRUD 不支持按 session_id 过滤，只能取最近一页再按会话筛选
        const res = await api.get<PageResult<SessionEvent>>(
          `${dbase}/agent-session-events${qs({ page: 1, page_size: 200, order_by: 'event_id DESC' })}`,
        )
        const list = (res.items || [])
          .filter((ev) => ev.session_id === session.session_id)
          .sort((a, b) => (Number(a.event_id) || 0) - (Number(b.event_id) || 0))
        setEvents(list)
      } catch (e) {
        setEvents([])
        setEventsErr(errText(e))
      } finally {
        setEventsLoading(false)
      }
    },
    [dbase],
  )

  /** 运行时会话详情：只有还在内存里的通话才有，404 视为正常 */
  const loadRuntime = useCallback(
    async (session: SessionRow) => {
      if (!tbase || !session.call_id) {
        setRuntime(null)
        return
      }
      try {
        const res = await api.get<RuntimeSession>(
          `${tbase}/sessions/${encodeURIComponent(session.call_id)}`,
        )
        setRuntime(res || null)
      } catch {
        setRuntime(null)
      }
    },
    [tbase],
  )

  const selectSession = (session: SessionRow) => {
    setActiveSession(session)
    setEvents([])
    setRuntime(null)
    void loadEvents(session)
    void loadRuntime(session)
  }

  /* ---------------------------- SSE ---------------------------- */

  useEffect(() => {
    if (!tenantId) return
    const token = getToken()
    if (!token) return

    const url = `${window.location.origin}/admin/v1/stream/observe${qs({ tenant: tenantId, token })}`
    let es: EventSource
    try {
      es = new EventSource(url)
    } catch (e) {
      setSseLastMsg(`实时流不可用：${errText(e)}`)
      return
    }

    const onHello = (event: Event) => {
      setSseConnected(true)
      try {
        const d = JSON.parse((event as MessageEvent<string>).data) as { subscribe?: number }
        setSseLastMsg(`已连接 · 订阅者 ${Number(d?.subscribe) || 0}`)
      } catch {
        setSseLastMsg('已连接')
      }
    }

    const onSessionEvent = (event: Event) => {
      try {
        const payload = JSON.parse((event as MessageEvent<string>).data) as ObserveEvent
        const row = payload.data as unknown as SessionEvent | null
        if (!row || !row.session_id) return
        setSseLastMsg(`${row.event_type} @ ${row.session_id}`)
        if (activeSessionRef.current?.session_id !== row.session_id) return
        setEvents((prev) =>
          prev.some((it) => Number(it.event_id) === Number(row.event_id)) ? prev : [...prev, row],
        )
      } catch {
        // 忽略无法解析的帧（心跳/异常数据）
      }
    }

    const onSessionUpdate = (event: Event) => {
      try {
        const payload = JSON.parse((event as MessageEvent<string>).data) as ObserveEvent
        const row = payload.data as unknown as SessionRow | null
        if (!row || !row.session_id) return
        setSseLastMsg(`会话 ${row.session_id} → ${row.status || ''}`)
        setSessions((prev) =>
          prev.some((it) => it.session_id === row.session_id)
            ? prev.map((it) => (it.session_id === row.session_id ? { ...it, ...row } : it))
            : prev,
        )
        if (activeSessionRef.current?.session_id === row.session_id) {
          setActiveSession((prev) => (prev ? { ...prev, ...row } : prev))
        }
      } catch {
        // 忽略无法解析的帧
      }
    }

    es.addEventListener('hello', onHello)
    es.addEventListener('agent_session_events', onSessionEvent)
    es.addEventListener('agent_sessions', onSessionUpdate)
    es.onopen = () => setSseConnected(true)
    es.onerror = () => {
      setSseConnected(false)
      setSseLastMsg('连接断开 · 浏览器自动重连中')
    }

    return () => {
      es.removeEventListener('hello', onHello)
      es.removeEventListener('agent_session_events', onSessionEvent)
      es.removeEventListener('agent_sessions', onSessionUpdate)
      es.close()
      setSseConnected(false)
    }
  }, [tenantId])

  /* ---------------------------- 渲染数据 ---------------------------- */

  const visibleSessions = useMemo(() => {
    const q = search.trim().toLowerCase()
    return sessions.filter((s) => {
      if (statusFilter && s.status !== statusFilter) return false
      if (!q) return true
      return `${s.session_id} ${s.call_id || ''} ${s.scenario_id || ''} ${s.origin_number || ''} ${s.destination || ''} ${s.trunk_id || ''} ${s.final_intent || ''}`
        .toLowerCase()
        .includes(q)
    })
  }, [sessions, statusFilter, search])

  const userTurns = useMemo(
    () => events.filter((ev) => ev.event_type === 'user_turn' || ev.event_type === 'asr_done').length,
    [events],
  )

  /* ---------------------------- 列定义 ---------------------------- */

  const columns: ColumnsType<SessionRow> = [
    {
      title: '通话',
      key: 'numbers',
      render: (_v, row) => (
        <div>
          <div style={{ fontWeight: 600, fontSize: 12 }}>
            {row.origin_number || '—'} → {row.destination || '—'}
          </div>
          <div className="mono" style={{ fontSize: 10, color: '#8c8c8c' }}>
            {row.session_id}
          </div>
        </div>
      ),
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 92,
      align: 'center',
      render: (_v, row) => (
        <Space size={4} wrap>
          <Tag color={statusColor(row.status)} style={{ marginInlineEnd: 0 }}>
            {statusLabel(row.status)}
          </Tag>
          {row.badcase ? (
            <Tag color="red" style={{ marginInlineEnd: 0 }}>
              BADCASE
            </Tag>
          ) : null}
        </Space>
      ),
    },
    {
      title: '意图',
      dataIndex: 'final_intent',
      width: 110,
      render: (_v, row) => (
        <span style={{ fontSize: 11 }}>{row.final_intent || <span className="muted">—</span>}</span>
      ),
    },
    {
      title: '时长',
      dataIndex: 'duration_ms',
      width: 76,
      align: 'center',
      render: (_v, row) => <span className="mono" style={{ fontSize: 11 }}>{fmtDuration(row.duration_ms)}</span>,
    },
    {
      title: '开始时间',
      dataIndex: 'start_at',
      width: 160,
      render: (_v, row) => <span className="muted">{fmtTime(row.start_at)}</span>,
    },
    {
      title: '操作',
      key: 'actions',
      width: 76,
      align: 'right',
      render: (_v, row) => (
        <Button
          type="link"
          size="small"
          onClick={() => selectSession(row)}
          disabled={activeSession?.session_id === row.session_id}
        >
          {activeSession?.session_id === row.session_id ? '观察中' : '观察'}
        </Button>
      ),
    },
  ]

  /* ---------------------------- 事件气泡 ---------------------------- */

  const renderEvent = (ev: SessionEvent) => {
    const role = eventRole(ev)
    const text = eventText(ev)
    const intent = pickStr(ev.data, 'intent')
    const skill = pickStr(ev.data, 'skill_id')
    const action = pickStr(ev.data, 'action')
    const time = fmtClock(ev.created_at)

    if (role === 'system') {
      return (
        <div key={ev.event_id} style={{ display: 'flex', gap: 10, marginBottom: 10 }}>
          <div
            style={{
              width: 26,
              height: 26,
              borderRadius: 13,
              background: '#faad14',
              color: '#fff',
              display: 'grid',
              placeItems: 'center',
              fontSize: 12,
              flex: '0 0 auto',
            }}
          >
            !
          </div>
          <div
            style={{
              flex: 1,
              minWidth: 0,
              background: '#fffbe6',
              border: '1px solid #ffe58f',
              borderRadius: 6,
              padding: '6px 10px',
              fontSize: 12,
              color: '#ad6800',
            }}
          >
            <span style={{ fontWeight: 600 }}>{ev.event_type}</span>
            {ev.leg ? <span className="mono" style={{ marginLeft: 6 }}>[{ev.leg}]</span> : null}
            {action ? <span style={{ marginLeft: 8 }}>→ {action}</span> : null}
            {text ? <div style={{ marginTop: 2, color: '#8c6d1f' }}>{text}</div> : null}
            <div style={{ fontSize: 10, color: '#bfbfbf', marginTop: 2 }}>{time}</div>
          </div>
        </div>
      )
    }

    const isUser = role === 'user'
    return (
      <div
        key={ev.event_id}
        style={{
          display: 'flex',
          gap: 10,
          marginBottom: 12,
          flexDirection: isUser ? 'row' : 'row-reverse',
        }}
      >
        <div
          style={{
            width: 26,
            height: 26,
            borderRadius: 13,
            background: isUser ? '#52c41a' : '#597ef7',
            color: '#fff',
            display: 'grid',
            placeItems: 'center',
            fontSize: 11,
            flex: '0 0 auto',
          }}
        >
          {isUser ? '客' : 'AI'}
        </div>
        <div style={{ flex: 1, minWidth: 0, display: 'flex', flexDirection: 'column', alignItems: isUser ? 'flex-start' : 'flex-end' }}>
          <div
            style={{
              background: isUser ? '#f6ffed' : '#f0f5ff',
              border: `1px solid ${isUser ? '#b7eb8f' : '#adc6ff'}`,
              borderRadius: 10,
              padding: '7px 11px',
              fontSize: 12,
              color: isUser ? '#237804' : '#1d39c4',
              whiteSpace: 'pre-wrap',
              wordBreak: 'break-word',
              maxWidth: '100%',
            }}
          >
            {text || <span style={{ color: '#bfbfbf' }}>（无文本，事件类型 {ev.event_type}）</span>}
          </div>
          <div style={{ display: 'flex', gap: 6, alignItems: 'center', fontSize: 10, color: '#bfbfbf', marginTop: 3 }}>
            {isUser && intent ? <Tag color="blue">意图:{intent}</Tag> : null}
            {!isUser && skill ? <Tag color="purple">技能:{skill}</Tag> : null}
            <span>{time}</span>
            <span className="mono">{ev.event_type}</span>
          </div>
        </div>
      </div>
    )
  }

  /* ---------------------------- 视图 ---------------------------- */

  const lineEntries = lineStatus ? Object.entries(lineStatus) : []

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {!tenantId ? (
        <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" />
      ) : null}
      {err ? (
        <Alert
          type="error"
          showIcon
          closable
          message={`读取会话列表失败：${err}`}
          onClose={() => setErr('')}
        />
      ) : null}

      <Row gutter={[12, 12]}>
        {/* ---------- 左：会话列表 ---------- */}
        <Col xs={24} xl={10}>
          <Card
            size="small"
            title={
              <Space size={8}>
                <span>会话列表</span>
                <Badge
                  status={sseConnected ? 'processing' : 'default'}
                  text={<span style={{ fontSize: 11 }}>{sseConnected ? 'LIVE' : '离线'}</span>}
                />
              </Space>
            }
            extra={
              <Space wrap size={8}>
                <Input
                  allowClear
                  size="small"
                  prefix={<SearchOutlined />}
                  placeholder="搜索会话 / 号码 / 场景"
                  style={{ width: 200 }}
                  value={search}
                  onChange={(e) => setSearch(e.target.value)}
                />
                <Select
                  allowClear
                  size="small"
                  style={{ width: 118 }}
                  placeholder="全部状态"
                  value={statusFilter || undefined}
                  onChange={(v) => setStatusFilter(v || '')}
                  options={STATUS_OPTIONS}
                />
                <Button
                  size="small"
                  icon={<ReloadOutlined />}
                  loading={loading}
                  onClick={() => void loadSessions()}
                >
                  刷新
                </Button>
              </Space>
            }
          >
            <div className="mono" style={{ fontSize: 10, color: '#bfbfbf', marginBottom: 6, minHeight: 14 }}>
              {sseLastMsg || '实时流未建立'}
            </div>

            <Table<SessionRow>
              size="small"
              rowKey="session_id"
              loading={loading}
              columns={columns}
              dataSource={visibleSessions}
              scroll={{ x: 640 }}
              locale={{
                emptyText: (
                  <Empty
                    image={Empty.PRESENTED_IMAGE_SIMPLE}
                    description={
                      statusFilter
                        ? '当前页没有该状态的会话，可翻页或清空筛选'
                        : '暂无会话，坐席通话产生后会出现'
                    }
                  />
                ),
              }}
              pagination={{
                current: page,
                pageSize,
                total,
                size: 'small',
                showSizeChanger: true,
                pageSizeOptions: ['10', '20', '50'],
                showTotal: (t) => `共 ${t} 个会话`,
                onChange: (p, ps) => {
                  setPage(ps === pageSize ? p : 1)
                  setPageSize(ps)
                },
              }}
            />
            <Typography.Text type="secondary" style={{ fontSize: 11 }}>
              分页走服务端；后端暂不支持状态过滤，状态筛选只作用于当前页。
            </Typography.Text>
          </Card>
        </Col>

        {/* ---------- 右：时间线 ---------- */}
        <Col xs={24} xl={14}>
          <Card
            size="small"
            title={
              activeSession ? (
                <Space size={8} wrap>
                  <span style={{ fontWeight: 600 }}>
                    {activeSession.origin_number || '—'} → {activeSession.destination || '—'}
                  </span>
                  <Tag color={statusColor(activeSession.status)}>
                    {statusLabel(activeSession.status)}
                  </Tag>
                  <span className="mono" style={{ fontSize: 10, color: '#8c8c8c' }}>
                    {activeSession.session_id}
                  </span>
                </Space>
              ) : (
                '事件时间线'
              )
            }
            extra={
              activeSession ? (
                <Space size={12}>
                  <span style={{ fontSize: 11, color: '#8c8c8c' }}>
                    意图 {activeSession.final_intent || '—'}
                  </span>
                  <span style={{ fontSize: 11, color: '#8c8c8c' }}>轮次 {userTurns}</span>
                  <span style={{ fontSize: 11, color: '#8c8c8c' }}>
                    时长 {fmtDuration(activeSession.duration_ms)}
                  </span>
                </Space>
              ) : null
            }
          >
            {!activeSession ? (
              <Empty description="在左侧点「观察」选择会话，查看客户与 AI 的逐轮事件" />
            ) : (
              <>
                {runtime ? (
                  <Descriptions size="small" column={2} bordered style={{ marginBottom: 10 }}>
                    <Descriptions.Item label="运行时状态">
                      {runtime.state || '—'}
                    </Descriptions.Item>
                    <Descriptions.Item label="当前技能">{runtime.skill || '—'}</Descriptions.Item>
                    <Descriptions.Item label="置信度">
                      {typeof runtime.confidence === 'number' ? runtime.confidence.toFixed(2) : '—'}
                    </Descriptions.Item>
                    <Descriptions.Item label="对话轮数">{runtime.chat_turns ?? '—'}</Descriptions.Item>
                    <Descriptions.Item label="RAG 命中">
                      {runtime.rag_used ? '是' : '否'}
                    </Descriptions.Item>
                    <Descriptions.Item label="call_id">
                      <span className="mono" style={{ fontSize: 11 }}>
                        {runtime.call_id || activeSession.call_id || '—'}
                      </span>
                    </Descriptions.Item>
                  </Descriptions>
                ) : null}

                {eventsErr ? (
                  <Alert type="error" showIcon style={{ marginBottom: 8, fontSize: 12 }} message={`读取事件失败：${eventsErr}`} />
                ) : null}

                <div style={{ maxHeight: 520, overflowY: 'auto', paddingRight: 4 }}>
                  {eventsLoading ? (
                    <div className="muted" style={{ padding: 16, textAlign: 'center' }}>
                      正在加载事件…
                    </div>
                  ) : events.length === 0 ? (
                    <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="该会话暂无事件明细" />
                  ) : (
                    events.map((ev) => renderEvent(ev))
                  )}
                </div>

                <Typography.Text type="secondary" style={{ fontSize: 11 }}>
                  仅展示最近 200 条事件（后端 CRUD 暂不支持按 session_id 过滤，为前端筛选）。
                </Typography.Text>
              </>
            )}
          </Card>
        </Col>
      </Row>

      {/* ---------- 线路状态 ---------- */}
      <Card
        size="small"
        title="线路与会话状态"
        extra={
          <Button size="small" icon={<ReloadOutlined />} onClick={() => void loadLineStatus()}>
            刷新
          </Button>
        }
      >
        {lineErr ? (
          <Alert type="warning" showIcon style={{ fontSize: 12 }} message={`线路状态不可用：${lineErr}`} />
        ) : (
          <Descriptions size="small" column={4} bordered>
            <Descriptions.Item label="活跃会话">{activeCount ?? '—'}</Descriptions.Item>
            {lineEntries.length === 0 ? (
              <Descriptions.Item label="线路状态" span={3}>
                <span className="muted">服务端暂未返回明细（GET /line-status 目前仅回租户 ID）</span>
              </Descriptions.Item>
            ) : (
              lineEntries.slice(0, 7).map(([key, value]) => (
                <Descriptions.Item key={key} label={key}>
                  <span className="mono" style={{ fontSize: 11 }}>
                    {typeof value === 'object' ? JSON.stringify(value) : String(value)}
                  </span>
                </Descriptions.Item>
              ))
            )}
          </Descriptions>
        )}
      </Card>
    </Space>
  )
}
