// 通话记录：整通列表 + 微信式逐轮对话详情 + 录音播放（整通 / 单条）
//
// 数据链路：
//   agent_sessions                → 整通维度（号码 / 时长 / 意向 / 录音是否有）
//   call_logs（speaker=user|bot） → 逐轮消息，同一轮共用 turn_id
//   /call-records/:sid/audio      → 整通录音（wav）
//   /call-records/:sid/turns/:tid/audio?speaker= → 单条录音切片
import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import type { CSSProperties } from 'react'
import {
  Button,
  Card,
  Checkbox,
  DatePicker,
  Divider,
  Drawer,
  Empty,
  Input,
  Select,
  Space,
  Spin,
  Table,
  Tag,
  Tooltip,
  Typography,
  message,
} from 'antd'
import type { TableProps } from 'antd'
import {
  CustomerServiceOutlined,
  DownloadOutlined,
  PauseCircleOutlined,
  PhoneOutlined,
  ReloadOutlined,
  SafetyCertificateOutlined,
  SoundOutlined,
} from '@ant-design/icons'
import dayjs from 'dayjs'
import type { Dayjs } from 'dayjs'
import { api, getBlob, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

const { RangePicker } = DatePicker

interface CallRecordRow {
  session_id: string
  call_id: string
  direction: string
  origin_number: string
  destination: string
  status: string
  start_at: string
  duration_ms: number
  final_intent: string
  intent_level: string
  termination_reason: string
  has_recording: boolean
  recording_ms: number
  turn_count: number
}

interface TurnRow {
  log_id: number
  seq: number
  turn_id: string
  speaker: 'user' | 'bot'
  text: string
  audio_text: string
  llm_reply: string
  tts_text: string
  intent: string
  confidence: number
  duration_ms: number
  started_ms: number
  ended_ms: number
}

interface TurnsResp {
  session: CallRecordRow
  items: TurnRow[]
  total: number
}

interface ListResp {
  items: CallRecordRow[]
  total: number
}

/** 质检维度明细（quality_results.dimensions 的元素） */
interface QualityDim {
  key: string
  label: string
  weight: number
  passed: boolean
  score: number
  detail: string
}

interface QualityResult {
  result_id: number
  session_id: string
  scorecard_id: number
  scorecard_name: string
  source: string
  score: number
  grade: string
  dimensions: QualityDim[]
  comment: string
  appeal_status: string
  appeal_reason: string
  created_at: string
}

const GRADE_COLOR: Record<string, string> = {
  A: 'green',
  B: 'blue',
  C: 'gold',
  D: 'red',
}

const APPEAL_TEXT: Record<string, string> = {
  none: '未申诉',
  pending: '申诉待复核',
  accepted: '申诉通过',
  rejected: '申诉驳回',
}

const INTENT_COLOR: Record<string, string> = {
  A: 'green',
  B: 'blue',
  C: 'gold',
  D: 'orange',
  E: 'red',
}

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

function fmtDuration(ms: number): string {
  if (!ms || ms < 0) return '00:00'
  const total = Math.floor(ms / 1000)
  const m = Math.floor(total / 60)
  const s = total % 60
  return `${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`
}

function fmtOffset(ms: number): string {
  if (!ms || ms < 0) return '00:00'
  return fmtDuration(ms)
}

/** 客户号码：呼入看主叫，呼出看被叫 */
function customerNumber(r: { direction: string; origin_number: string; destination: string }): string {
  return r.direction === 'inbound' ? r.origin_number || r.destination : r.destination || r.origin_number
}

export default function CallRecords() {
  const tenantId = useTenantId()
  const base = useMemo(() => (tenantId ? `${tenantBase(tenantId)}/call-records` : ''), [tenantId])
  const qBase = useMemo(() => (tenantId ? `${tenantBase(tenantId)}/quality` : ''), [tenantId])

  /* ---------------- 列表 ---------------- */
  const [rows, setRows] = useState<CallRecordRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)

  const [keywordInput, setKeywordInput] = useState('')
  const [keyword, setKeyword] = useState('')
  const [direction, setDirection] = useState('')
  const [recFilter, setRecFilter] = useState('')
  const [inTranscript, setInTranscript] = useState(false)
  const [range, setRange] = useState<[Dayjs, Dayjs] | null>(null)

  const listQuery = useMemo(
    () =>
      qs({
        page,
        page_size: pageSize,
        keyword,
        direction,
        has_recording: recFilter === '1' ? '1' : '',
        in_transcript: inTranscript ? '1' : '',
        from: range?.[0] ? range[0].format('YYYY-MM-DD') : '',
        to: range?.[1] ? range[1].format('YYYY-MM-DD') : '',
      }),
    [page, pageSize, keyword, direction, recFilter, inTranscript, range],
  )

  const load = useCallback(
    async (silent?: boolean) => {
      if (!base) return
      if (!silent) setLoading(true)
      try {
        const r = await api.get<ListResp>(`${base}${listQuery}`)
        setRows(r.items || [])
        setTotal(Number(r.total) || 0)
      } catch (e) {
        message.error(`加载通话记录失败：${errText(e)}`)
      } finally {
        if (!silent) setLoading(false)
      }
    },
    [base, listQuery],
  )

  useEffect(() => {
    void load()
  }, [load])

  /** 导出 CSV：与当前筛选条件一致（后端流式写，最多 5 万行） */
  const exportCsv = useCallback(async () => {
    if (!base) return
    try {
      const blob = await getBlob(`${base}/export${listQuery}`)
      const url = URL.createObjectURL(blob)
      const a = document.createElement('a')
      a.href = url
      a.download = `通话记录-${dayjs().format('YYYYMMDD-HHmmss')}.csv`
      a.click()
      setTimeout(() => URL.revokeObjectURL(url), 1000)
      message.success('已开始下载 CSV')
    } catch (e) {
      message.error(`导出失败：${errText(e)}`)
    }
  }, [base, listQuery])

  /* ---------------- 详情 ---------------- */
  const [open, setOpen] = useState(false)
  const [active, setActive] = useState<CallRecordRow | null>(null)
  const [turns, setTurns] = useState<TurnRow[]>([])
  const [turnsLoading, setTurnsLoading] = useState(false)

  /* ---------------- 质检 ---------------- */
  const [qResults, setQResults] = useState<QualityResult[]>([])
  const [qLoading, setQLoading] = useState(false)
  const [qScoring, setQScoring] = useState('')
  const [appealFor, setAppealFor] = useState(0)
  const [appealReason, setAppealReason] = useState('')

  /* ---------------- 播放器（整通 / 单条共用一个 audio） ---------------- */
  const playerRef = useRef<HTMLAudioElement | null>(null)
  const [curUrl, setCurUrl] = useState('')
  const [curLabel, setCurLabel] = useState('')
  const [playingKey, setPlayingKey] = useState('')
  const [bufKey, setBufKey] = useState('')

  const stopAndReset = useCallback(() => {
    playerRef.current?.pause()
    setPlayingKey('')
    setCurUrl((old) => {
      if (old) URL.revokeObjectURL(old)
      return ''
    })
    setCurLabel('')
  }, [])

  const playAudio = useCallback(
    async (path: string, key: string, label: string) => {
      if (playingKey === key) {
        stopAndReset()
        return
      }
      setBufKey(key)
      try {
        const blob = await getBlob(path)
        const url = URL.createObjectURL(blob)
        setCurUrl((old) => {
          if (old) URL.revokeObjectURL(old)
          return url
        })
        setCurLabel(label)
        setPlayingKey(key)
        // 等 <audio src> 换完再播
        setTimeout(() => {
          void playerRef.current?.play().catch(() => undefined)
        }, 0)
      } catch (e) {
        message.warning(`录音不可播放：${errText(e)}`)
      } finally {
        setBufKey('')
      }
    },
    [playingKey, stopAndReset],
  )

  useEffect(() => () => stopAndReset(), [stopAndReset])

  /** 加载某通会话已有的质检结果 */
  const loadQuality = useCallback(
    async (sessionId: string) => {
      if (!qBase) return
      setQLoading(true)
      try {
        const r = await api.get<{ items: QualityResult[] }>(
          `${qBase}/results${qs({ session_id: sessionId })}`,
        )
        setQResults(r.items || [])
      } catch {
        setQResults([])
      } finally {
        setQLoading(false)
      }
    },
    [qBase],
  )

  /** 触发评分：rule = 规则维度；llm = 大模型打分 */
  const runScore = useCallback(
    async (source: 'rule' | 'llm') => {
      if (!qBase || !active) return
      setQScoring(source)
      try {
        await api.post(`${qBase}/score`, { session_id: active.session_id, source })
        message.success(source === 'llm' ? 'AI 质检完成' : '规则质检完成')
        await loadQuality(active.session_id)
      } catch (e) {
        message.error(`质检失败：${errText(e)}`)
      } finally {
        setQScoring('')
      }
    },
    [qBase, active, loadQuality],
  )

  /** 提交申诉 */
  const submitAppeal = useCallback(
    async (resultId: number) => {
      if (!qBase) return
      if (!appealReason.trim()) {
        message.warning('请填写申诉原因')
        return
      }
      try {
        await api.post(`${qBase}/results/${resultId}/appeal`, { reason: appealReason.trim() })
        message.success('申诉已提交，等待复核')
        setAppealFor(0)
        setAppealReason('')
        if (active) await loadQuality(active.session_id)
      } catch (e) {
        message.error(`提交申诉失败：${errText(e)}`)
      }
    },
    [qBase, appealReason, active, loadQuality],
  )

  const openDetail = useCallback(
    async (row: CallRecordRow) => {
      setActive(row)
      setOpen(true)
      setTurns([])
      setQResults([])
      stopAndReset()
      if (!base) return
      void loadQuality(row.session_id)
      setTurnsLoading(true)
      try {
        const r = await api.get<TurnsResp>(`${base}/${encodeURIComponent(row.session_id)}/turns`)
        setTurns(r.items || [])
        if (r.session) setActive({ ...row, ...r.session })
      } catch (e) {
        message.error(`加载对话失败：${errText(e)}`)
      } finally {
        setTurnsLoading(false)
      }
    },
    [base, stopAndReset, loadQuality],
  )

  const closeDetail = useCallback(() => {
    setOpen(false)
    stopAndReset()
  }, [stopAndReset])

  /* ---------------- 列 ---------------- */
  const columns: TableProps<CallRecordRow>['columns'] = [
    {
      title: '开始时间',
      key: 'start_at',
      width: 150,
      render: (_v, r) => (
        <span style={{ fontSize: 12 }}>{r.start_at ? dayjs(r.start_at).format('MM-DD HH:mm:ss') : '-'}</span>
      ),
    },
    {
      title: '方向',
      key: 'direction',
      width: 72,
      render: (_v, r) =>
        r.direction === 'inbound' ? <Tag color="blue">呼入</Tag> : <Tag color="green">呼出</Tag>,
    },
    {
      title: '客户号码',
      key: 'phone',
      width: 140,
      render: (_v, r) => (
        <span className="mono" style={{ fontSize: 12 }}>
          {customerNumber(r) || '-'}
        </span>
      ),
    },
    {
      title: '时长',
      key: 'duration',
      width: 80,
      render: (_v, r) => <span style={{ fontSize: 12 }}>{fmtDuration(r.duration_ms)}</span>,
    },
    {
      title: '轮次',
      key: 'turn_count',
      width: 64,
      render: (_v, r) => <span style={{ fontSize: 12 }}>{r.turn_count || 0}</span>,
    },
    {
      title: '意向',
      key: 'intent',
      width: 150,
      render: (_v, r) => (
        <Space size={4}>
          {r.intent_level ? (
            <Tag color={INTENT_COLOR[r.intent_level] || 'default'}>{r.intent_level}</Tag>
          ) : null}
          <span style={{ fontSize: 12, color: '#475569' }}>{r.final_intent || '-'}</span>
        </Space>
      ),
    },
    {
      title: '录音',
      key: 'recording',
      width: 80,
      render: (_v, r) =>
        r.has_recording ? <Tag color="green">有</Tag> : <Tag>无</Tag>,
    },
    {
      title: '操作',
      key: 'op',
      width: 96,
      render: (_v, r) => (
        <Button type="link" size="small" onClick={() => void openDetail(r)}>
          对话详情
        </Button>
      ),
    },
  ]

  /* ---------------- 详情渲染 ---------------- */
  const renderTurns = () => {
    if (turnsLoading) {
      return (
        <div style={{ padding: 32, textAlign: 'center' }}>
          <Spin tip="加载对话…">
            <div style={{ padding: 24 }} />
          </Spin>
        </div>
      )
    }
    if (!turns.length) {
      return <Empty description="本通暂无逐轮对话记录" />
    }
    return turns.map((t) => {
      const isUser = t.speaker === 'user'
      const key = `${t.seq}`
      const hasSlice = active?.has_recording && t.ended_ms > t.started_ms
      return (
        <div
          key={key}
          style={{ display: 'flex', justifyContent: isUser ? 'flex-start' : 'flex-end', marginBottom: 14 }}
        >
          {isUser ? (
            <div style={avatarStyle('#94a3b8')}>客</div>
          ) : null}
          <div style={{ maxWidth: '74%', marginLeft: isUser ? 8 : 0, marginRight: isUser ? 0 : 8 }}>
            <div
              style={{
                fontSize: 11,
                color: '#94a3b8',
                marginBottom: 4,
                textAlign: isUser ? 'left' : 'right',
              }}
            >
              {isUser ? '客户' : 'AI 客服'} · {fmtOffset(t.started_ms || 0)}
              {!isUser && t.intent ? (
                <Tag style={{ marginInlineStart: 6, marginInlineEnd: 0 }} color="blue">
                  {t.intent}
                </Tag>
              ) : null}
            </div>
            <div
              style={{
                background: isUser ? '#ffffff' : '#e7ffdb',
                border: `1px solid ${isUser ? '#e2e8f0' : '#c8efb4'}`,
                borderRadius: isUser ? '2px 10px 10px 10px' : '10px 2px 10px 10px',
                padding: '8px 10px',
                boxShadow: '0 1px 2px rgba(15,23,42,0.04)',
              }}
            >
              <div style={{ fontSize: 13, lineHeight: 1.6, whiteSpace: 'pre-wrap', wordBreak: 'break-word' }}>
                {t.text || <span style={{ color: '#cbd5e1' }}>（空消息）</span>}
              </div>
              <div style={{ marginTop: 4, display: 'flex', justifyContent: 'flex-end' }}>
                {hasSlice ? (
                  <Tooltip title="播放这一条录音">
                    <Button
                      size="small"
                      type="text"
                      loading={bufKey === key}
                      icon={playingKey === key ? <PauseCircleOutlined /> : <SoundOutlined />}
                      style={{ fontSize: 11, color: playingKey === key ? '#1677ff' : '#64748b', padding: '0 4px' }}
                      onClick={() =>
                        void playAudio(
                          `${base}/${encodeURIComponent(active!.session_id)}/turns/${encodeURIComponent(
                            t.turn_id,
                          )}/audio${qs({ speaker: t.speaker })}`,
                          key,
                          `${isUser ? '客户' : 'AI'} · ${fmtOffset(t.started_ms || 0)}`,
                        )
                      }
                    >
                      {playingKey === key ? '停止' : '录音'}
                    </Button>
                  </Tooltip>
                ) : (
                  <span style={{ fontSize: 11, color: '#cbd5e1' }}>无录音</span>
                )}
              </div>
            </div>
          </div>
          {isUser ? null : <div style={avatarStyle('#1677ff')}>AI</div>}
        </div>
      )
    })
  }

  return (
    <Card
      size="small"
      title={
        <Space size={6}>
          <CustomerServiceOutlined />
          <span>通话记录</span>
          <Typography.Text type="secondary" style={{ fontSize: 12, fontWeight: 400 }}>
            共 {total} 通
          </Typography.Text>
        </Space>
      }
      extra={
        <Space size={6} wrap>
          <Input.Search
            allowClear
            size="small"
            placeholder="号码 / 通话ID / 对话内容"
            style={{ width: 200 }}
            value={keywordInput}
            onChange={(e) => setKeywordInput(e.target.value)}
            onSearch={(v) => {
              setPage(1)
              setKeyword(v.trim())
            }}
          />
          <Tooltip title="关键词同时匹配逐轮对话内容（ASR 原文 / 机器人回复）">
            <Checkbox
              checked={inTranscript}
              onChange={(e) => {
                setPage(1)
                setInTranscript(e.target.checked)
              }}
            >
              <span style={{ fontSize: 12 }}>含对话内容</span>
            </Checkbox>
          </Tooltip>
          <Select
            size="small"
            allowClear
            placeholder="方向"
            style={{ width: 96 }}
            value={direction || undefined}
            onChange={(v) => {
              setPage(1)
              setDirection(v || '')
            }}
            options={[
              { value: 'inbound', label: '呼入' },
              { value: 'outbound', label: '呼出' },
            ]}
          />
          <Select
            size="small"
            allowClear
            placeholder="录音"
            style={{ width: 104 }}
            value={recFilter || undefined}
            onChange={(v) => {
              setPage(1)
              setRecFilter(v || '')
            }}
            options={[
              { value: '1', label: '有录音' },
              { value: '0', label: '全部' },
            ]}
          />
          <RangePicker
            size="small"
            style={{ width: 220 }}
            value={range}
            onChange={(v) => {
              setPage(1)
              setRange(v && v[0] && v[1] ? [v[0], v[1]] : null)
            }}
          />
          <Button size="small" icon={<DownloadOutlined />} onClick={() => void exportCsv()}>
            导出 CSV
          </Button>
          <Button size="small" icon={<ReloadOutlined />} onClick={() => void load()}>
            刷新
          </Button>
        </Space>
      }
    >
      <Table<CallRecordRow>
        rowKey="session_id"
        size="small"
        loading={loading}
        columns={columns}
        dataSource={rows}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (n) => `共 ${n} 条`,
          onChange: (p, ps) => {
            setPage(p)
            setPageSize(ps)
          },
        }}
        locale={{ emptyText: <Empty description="暂无通话记录（AI 会话结束后自动生成）" /> }}
      />

      <Drawer
        open={open}
        onClose={closeDetail}
        width={620}
        title={
          active ? (
            <Space size={8} wrap>
              <PhoneOutlined />
              <span className="mono">{customerNumber(active) || '-'}</span>
              {active.direction === 'inbound' ? <Tag color="blue">呼入</Tag> : <Tag color="green">呼出</Tag>}
              <Typography.Text type="secondary" style={{ fontSize: 12, fontWeight: 400 }}>
                {active.start_at ? dayjs(active.start_at).format('YYYY-MM-DD HH:mm:ss') : ''} ·{' '}
                {fmtDuration(active.duration_ms)}
              </Typography.Text>
            </Space>
          ) : (
            '对话详情'
          )
        }
      >
        {active ? (
          <>
            <Card size="small" style={{ marginBottom: 12, background: '#fafafa' }}>
              <Space direction="vertical" size={6} style={{ width: '100%' }}>
                <Space size={8} wrap>
                  <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                    最终意向：
                  </Typography.Text>
                  {active.intent_level ? (
                    <Tag color={INTENT_COLOR[active.intent_level] || 'default'}>{active.intent_level}</Tag>
                  ) : null}
                  <span style={{ fontSize: 12 }}>{active.final_intent || '-'}</span>
                  <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                    轮次：{turns.filter((t) => t.speaker === 'user').length}
                  </Typography.Text>
                </Space>

                {active.has_recording ? (
                  <Space size={6} style={{ width: '100%' }} align="center">
                    <Button
                      size="small"
                      icon={<SoundOutlined />}
                      loading={bufKey === 'whole'}
                      onClick={() =>
                        void playAudio(
                          `${base}/${encodeURIComponent(active.session_id)}/audio`,
                          'whole',
                          '整通录音',
                        )
                      }
                    >
                      {playingKey === 'whole' ? '停止' : '播放整通录音'}
                    </Button>
                    <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                      {curLabel ? `正在播放：${curLabel}` : '整通录音可播放，气泡内可单独播放每一条'}
                    </Typography.Text>
                  </Space>
                ) : (
                  <Typography.Text type="warning" style={{ fontSize: 12 }}>
                    本通未生成录音文件（录音开关未开启或话单未回填 rec_path）
                  </Typography.Text>
                )}

                {curUrl ? (
                  <audio
                    ref={playerRef}
                    src={curUrl}
                    controls
                    onEnded={() => setPlayingKey('')}
                    style={{ width: '100%', height: 34 }}
                  />
                ) : null}
              </Space>
            </Card>

            {/* 质检：规则维度 / AI 打分 + 申诉（闭环：通话记录 → 质检 → 申诉） */}
            <Card
              size="small"
              style={{ marginBottom: 12 }}
              title={
                <Space size={6}>
                  <SafetyCertificateOutlined />
                  <span style={{ fontSize: 13 }}>质检评分</span>
                </Space>
              }
              extra={
                <Space size={6}>
                  <Button size="small" loading={qScoring === 'rule'} onClick={() => void runScore('rule')}>
                    规则评分
                  </Button>
                  <Button size="small" loading={qScoring === 'llm'} onClick={() => void runScore('llm')}>
                    AI 评分
                  </Button>
                </Space>
              }
            >
              {qLoading ? (
                <Spin size="small" />
              ) : qResults.length === 0 ? (
                <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                  尚未质检：点右上角按钮即可生成评分（可重复评分，覆盖上次结果）
                </Typography.Text>
              ) : (
                qResults.map((q) => (
                  <div key={q.result_id} style={{ marginBottom: 12 }}>
                    <Space size={6} wrap>
                      <Tag color={GRADE_COLOR[q.grade] || 'default'} style={{ fontWeight: 600 }}>
                        {q.grade || '-'}
                      </Tag>
                      <Typography.Text strong>{Number(q.score || 0).toFixed(1)} 分</Typography.Text>
                      <Typography.Text type="secondary" style={{ fontSize: 12 }}>
                        {q.source === 'llm' ? 'AI 评分' : '规则评分'} · {q.scorecard_name || '默认质检卡'}
                      </Typography.Text>
                      <Tag
                        color={
                          q.appeal_status === 'pending'
                            ? 'gold'
                            : q.appeal_status === 'accepted'
                              ? 'green'
                              : q.appeal_status === 'rejected'
                                ? 'red'
                                : 'default'
                        }
                      >
                        {APPEAL_TEXT[q.appeal_status] || q.appeal_status || '未申诉'}
                      </Tag>
                      {q.appeal_status === 'none' || !q.appeal_status ? (
                        <Button
                          type="link"
                          size="small"
                          style={{ padding: 0, fontSize: 12 }}
                          onClick={() => {
                            setAppealFor(q.result_id)
                            setAppealReason('')
                          }}
                        >
                          申诉
                        </Button>
                      ) : null}
                    </Space>

                    <div style={{ marginTop: 6 }}>
                      {(q.dimensions || []).map((d) => (
                        <div
                          key={d.key}
                          style={{ display: 'flex', alignItems: 'flex-start', gap: 8, fontSize: 12, lineHeight: 1.9 }}
                        >
                          <Tag color={d.passed ? 'green' : 'red'} style={{ marginInlineEnd: 0 }}>
                            {d.passed ? '通过' : '未过'}
                          </Tag>
                          <span style={{ minWidth: 104, color: '#334155' }}>{d.label || d.key}</span>
                          <span style={{ color: '#94a3b8' }}>{d.detail}</span>
                        </div>
                      ))}
                    </div>

                    {q.comment ? (
                      <div style={{ fontSize: 12, color: '#64748b', marginTop: 4 }}>{q.comment}</div>
                    ) : null}

                    {appealFor === q.result_id ? (
                      <div style={{ marginTop: 6 }}>
                        <Input.TextArea
                          rows={2}
                          value={appealReason}
                          onChange={(e) => setAppealReason(e.target.value)}
                          placeholder="填写申诉原因（提交后进入待复核）"
                        />
                        <Space size={6} style={{ marginTop: 6 }}>
                          <Button size="small" type="primary" onClick={() => void submitAppeal(q.result_id)}>
                            提交申诉
                          </Button>
                          <Button size="small" onClick={() => setAppealFor(0)}>
                            取消
                          </Button>
                        </Space>
                      </div>
                    ) : null}

                    {q.appeal_reason ? (
                      <div style={{ fontSize: 12, color: '#94a3b8', marginTop: 4 }}>
                        申诉原因：{q.appeal_reason}
                      </div>
                    ) : null}
                  </div>
                ))
              )}
            </Card>

            <Divider style={{ margin: '4px 0 10px' }} />

            <div
              style={{
                maxHeight: 'calc(100vh - 300px)',
                overflowY: 'auto',
                padding: '4px 2px',
                background: '#f5f5f5',
                borderRadius: 8,
              }}
            >
              {renderTurns()}
            </div>
          </>
        ) : null}
      </Drawer>
    </Card>
  )
}

function avatarStyle(bg: string): CSSProperties {
  return {
    width: 30,
    height: 30,
    borderRadius: 6,
    background: bg,
    color: '#fff',
    fontSize: 11,
    display: 'grid',
    placeItems: 'center',
    flex: '0 0 auto',
  }
}
