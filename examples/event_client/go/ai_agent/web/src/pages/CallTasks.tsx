import { useCallback, useEffect, useMemo, useState } from 'react'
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
  Row,
  Select,
  Space,
  Statistic,
  Switch,
  Table,
  Tag,
  Typography,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  DeleteOutlined,
  EditOutlined,
  PlayCircleOutlined,
  PlusOutlined,
  ReloadOutlined,
  SearchOutlined,
  StopOutlined,
} from '@ant-design/icons'
import { Link } from 'react-router-dom'
import { api, dbBase, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/**
 * 呼叫任务 —— campaigns 表的快捷管理视图。
 *
 * 与「任务监控」（/campaign-monitor，四步外呼向导 + 号码池）定位不同：
 * 这里只做任务的快速增删改 + 启停，复杂的号码导入/池统计请去任务监控页。
 */

/* ------------------------------------------------------------------ */
/* 后端返回结构                                                        */
/* ------------------------------------------------------------------ */

/** campaigns 行（pg.Campaign） */
interface CampaignRow {
  campaign_id: string
  tenant_id?: string
  name: string
  display_name?: string | null
  scenario_id?: string | null
  flow_template_id?: number | null
  number_group_id?: string | null
  line_group?: string | null
  concurrent_limit?: number
  caller_id?: string | null
  caller_id_pool?: string[] | null
  status?: string
  priority?: number
  total_count?: number
  dialed_count?: number
  connected_count?: number
  success_count?: number
  failure_count?: number
  answer_rate?: number
  time_window_start?: string | null
  time_window_end?: string | null
  voicemail_strategy?: string | null
  dnc_enabled?: boolean
  retry_max_attempts?: number
  retry_intervals_min?: string | null
  scheduled_at?: string | null
  created_at?: string | null
  updated_at?: string | null
}

/** GET /tenants/{tid}/campaigns —— 内存调度器活跃任务快照 */
interface ActiveCampaign {
  campaign_id: string
  name?: string
  status?: string
  dialed?: number
  connected?: number
  in_flight?: number
  limit?: number
  last_error?: string
}

/* ------------------------------------------------------------------ */
/* 常量与纯函数                                                        */
/* ------------------------------------------------------------------ */

const STATUS_META: Record<string, { label: string; color: string }> = {
  draft: { label: '草稿', color: 'default' },
  scheduled: { label: '定时', color: 'geekblue' },
  running: { label: '运行中', color: 'green' },
  paused: { label: '已暂停', color: 'orange' },
  finished: { label: '已完成', color: 'default' },
  failed: { label: '失败', color: 'red' },
}

const STATUS_OPTIONS = [
  { value: 'draft', label: '草稿' },
  { value: 'scheduled', label: '定时' },
  { value: 'running', label: '运行中' },
  { value: 'paused', label: '已暂停' },
  { value: 'finished', label: '已完成' },
  { value: 'failed', label: '失败' },
]

const VOICEMAIL_OPTIONS = [
  { value: '', label: '默认' },
  { value: 'skip', label: '跳过语音信箱' },
  { value: 'treat_as_connect', label: '当作已接通' },
  { value: 'hangup', label: '立即挂断' },
  { value: 'play_message', label: '留言播放' },
]

function statusLabel(value?: string | null): string {
  return (value && STATUS_META[value]?.label) || value || '草稿'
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

/** 成功率 = 成功 / 已拨 */
function successRate(row: CampaignRow): number {
  const dialed = Number(row.dialed_count) || 0
  if (!dialed) return 0
  return ((Number(row.success_count) || 0) * 100) / dialed
}

function rateColor(rate: number): string {
  if (rate >= 40) return '#389e0d'
  if (rate >= 15) return '#d46b08'
  return '#8c8c8c'
}

/** 新建任务的默认 ID */
function newCampaignId(): string {
  return `cp-${Date.now().toString(36)}`
}

/* ------------------------------------------------------------------ */
/* 表单模型                                                            */
/* ------------------------------------------------------------------ */

interface CampaignForm {
  campaign_id: string
  name: string
  display_name: string
  scenario_id: string
  line_group: string
  concurrent_limit: number
  caller_id: string
  total_count: number
  priority: number
  status: string
  time_window_start: string
  time_window_end: string
  voicemail_strategy: string
  dnc_enabled: boolean
  retry_max_attempts: number
  retry_intervals_min: string
}

const EMPTY_FORM: CampaignForm = {
  campaign_id: '',
  name: '',
  display_name: '',
  scenario_id: '',
  line_group: '',
  concurrent_limit: 10,
  caller_id: '',
  total_count: 0,
  priority: 50,
  status: 'draft',
  time_window_start: '',
  time_window_end: '',
  voicemail_strategy: '',
  dnc_enabled: true,
  retry_max_attempts: 3,
  retry_intervals_min: '5,30,120',
}

/* ------------------------------------------------------------------ */
/* 页面                                                                */
/* ------------------------------------------------------------------ */

export default function CallTasks() {
  const { message, modal } = App.useApp()
  const tenantId = useTenantId()
  const [form] = Form.useForm<CampaignForm>()

  const dbase = tenantId ? dbBase(tenantId) : ''
  const tbase = tenantId ? tenantBase(tenantId) : ''

  /* ---------------- 列表 ---------------- */
  const [rows, setRows] = useState<CampaignRow[]>([])
  const [search, setSearch] = useState('')
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [statusFilter, setStatusFilter] = useState('')
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')

  /* ---------------- 内存调度器 ---------------- */
  const [active, setActive] = useState<ActiveCampaign[]>([])
  const [activeErr, setActiveErr] = useState('')

  /* ---------------- 编辑抽屉 ---------------- */
  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<CampaignRow | null>(null)
  const [saving, setSaving] = useState(false)
  const [busyId, setBusyId] = useState('')

  const activeIds = useMemo(() => new Set(active.map((a) => a.campaign_id)), [active])

  /* ---------------------------- 加载 ---------------------------- */

  const loadList = useCallback(
    async (silent?: boolean) => {
      if (!dbase) return
      if (!silent) setLoading(true)
      try {
        const res = await api.get<PageResult<CampaignRow>>(
          `${dbase}/campaigns${qs({ page, page_size: pageSize, order_by: 'created_at DESC' })}`,
        )
        setRows(res.items || [])
        setTotal(Number(res.total) || 0)
        if (!silent) setErr('')
      } catch (e) {
        if (!silent) {
          setRows([])
          setTotal(0)
          setErr(errText(e))
        }
      } finally {
        if (!silent) setLoading(false)
      }
    },
    [dbase, page, pageSize],
  )

  const loadActive = useCallback(async () => {
    if (!tbase) return
    try {
      const res = await api.get<ActiveCampaign[] | null>(`${tbase}/campaigns`)
      setActive(Array.isArray(res) ? res : [])
      setActiveErr('')
    } catch (e) {
      setActive([])
      setActiveErr(errText(e))
    }
  }, [tbase])

  useEffect(() => {
    void loadList()
  }, [loadList])

  /** 调度器快照 5s 轮询：页面隐藏时跳过，卸载清理 timer */
  useEffect(() => {
    void loadActive()
    const timer = window.setInterval(() => {
      if (document.hidden) return
      void loadActive()
    }, 5000)
    return () => window.clearInterval(timer)
  }, [loadActive])

  /* ---------------------------- 表单 ---------------------------- */

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      ...EMPTY_FORM,
      campaign_id: newCampaignId(),
      name: `任务_${Date.now().toString(36).slice(-4)}`,
    })
    setOpen(true)
  }

  const openEdit = (row: CampaignRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      campaign_id: row.campaign_id,
      name: row.name || '',
      display_name: row.display_name || '',
      scenario_id: row.scenario_id || '',
      line_group: row.line_group || '',
      concurrent_limit: Number(row.concurrent_limit) || 10,
      caller_id: row.caller_id || '',
      total_count: Number(row.total_count) || 0,
      priority: Number(row.priority) || 50,
      status: row.status || 'draft',
      time_window_start: row.time_window_start || '',
      time_window_end: row.time_window_end || '',
      voicemail_strategy: row.voicemail_strategy || '',
      dnc_enabled: !!row.dnc_enabled,
      retry_max_attempts: Number(row.retry_max_attempts) || 0,
      retry_intervals_min: row.retry_intervals_min || '',
    })
    setOpen(true)
  }

  const submit = async () => {
    if (!dbase) return
    let values: CampaignForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    // PUT 为全量覆盖：未在表单里的列（统计数据、定时时间、创建人等）必须原样回写
    const payload: Record<string, unknown> = {
      ...(editing || {}),
      campaign_id: (editing?.campaign_id || values.campaign_id || '').trim(),
      name: values.name.trim(),
      display_name: values.display_name.trim(),
      scenario_id: values.scenario_id.trim(),
      line_group: values.line_group.trim(),
      concurrent_limit: Number(values.concurrent_limit) || 10,
      caller_id: values.caller_id.trim(),
      total_count: Number(values.total_count) || 0,
      priority: Number(values.priority) || 50,
      status: values.status,
      time_window_start: values.time_window_start.trim(),
      time_window_end: values.time_window_end.trim(),
      voicemail_strategy: values.voicemail_strategy,
      dnc_enabled: !!values.dnc_enabled,
      retry_max_attempts: Number(values.retry_max_attempts) || 0,
      retry_intervals_min: values.retry_intervals_min.trim(),
    }

    setSaving(true)
    try {
      if (editing) {
        await api.put(`${dbase}/campaigns/${encodeURIComponent(editing.campaign_id)}`, payload)
        message.success('呼叫任务已保存')
      } else {
        await api.post(`${dbase}/campaigns`, payload)
        message.success('呼叫任务已创建')
      }
      setOpen(false)
      setEditing(null)
      await loadList()
    } catch (e) {
      message.error(`${editing ? '保存' : '创建'}失败：${errText(e)}`)
    } finally {
      setSaving(false)
    }
  }

  /* ---------------------------- 启停 / 删除 ---------------------------- */

  /** 启动走内存调度器专用端点（需要 JSON body，缺字段会 400） */
  const startCampaign = async (row: CampaignRow) => {
    if (!tbase) return
    setBusyId(row.campaign_id)
    try {
      await api.post(`${tbase}/campaigns/${encodeURIComponent(row.campaign_id)}/start`, {
        name: row.display_name || row.name,
        scenario_id: row.scenario_id || '',
        line_group: row.line_group || '',
        concurrent_limit: Number(row.concurrent_limit) || 10,
        caller_id: row.caller_id || '',
      })
      message.success(`已提交启动：${row.display_name || row.name}`)
      await Promise.all([loadActive(), loadList(true)])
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
    } finally {
      setBusyId('')
    }
  }

  const stopCampaign = (row: CampaignRow) => {
    if (!tbase) return
    modal.confirm({
      title: '停止任务',
      content: `停止「${row.display_name || row.name}」将结束本轮外呼（号码池保留）。确定继续？`,
      okText: '停止',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.post(`${tbase}/campaigns/${encodeURIComponent(row.campaign_id)}/stop`)
          message.success('已停止')
          await Promise.all([loadActive(), loadList(true)])
        } catch (e) {
          message.error(`停止失败：${errText(e)}`)
        }
      },
    })
  }

  const removeCampaign = (row: CampaignRow) => {
    if (!dbase) return
    modal.confirm({
      title: `删除任务「${row.display_name || row.name}」？`,
      content: '删除后不可恢复；正在调度中的任务请先停止再删除。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${dbase}/campaigns/${encodeURIComponent(row.campaign_id)}`)
          message.success('已删除')
          if (editing?.campaign_id === row.campaign_id) {
            setOpen(false)
            setEditing(null)
          }
          await loadList()
        } catch (e) {
          message.error(`删除失败：${errText(e)}`)
        }
      },
    })
  }

  /* ---------------------------- 统计 ---------------------------- */

  const visible = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (statusFilter && (r.status || 'draft') !== statusFilter) return false
      if (!q) return true
      return `${r.display_name || ''} ${r.name || ''} ${r.campaign_id || ''}`.toLowerCase().includes(q)
    })
  }, [rows, statusFilter, search])

  const stats = useMemo(() => {
    const sum = (pick: (r: CampaignRow) => number) =>
      rows.reduce((acc, r) => acc + (Number(pick(r)) || 0), 0)
    const dialed = sum((r) => r.dialed_count || 0)
    const success = sum((r) => r.success_count || 0)
    return {
      dialed,
      connected: sum((r) => r.connected_count || 0),
      success,
      rate: dialed ? (success * 100) / dialed : 0,
    }
  }, [rows])

  /* ---------------------------- 列定义 ---------------------------- */

  const columns: ColumnsType<CampaignRow> = [
    {
      title: '任务',
      key: 'name',
      width: 220,
      render: (_v, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.display_name || row.name}</div>
          <div className="mono" style={{ fontSize: 10, color: '#8c8c8c' }}>
            {row.campaign_id}
          </div>
        </div>
      ),
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 96,
      align: 'center',
      render: (_v, row) => (
        <Space size={4}>
          <Tag color={statusColor(row.status)} style={{ marginInlineEnd: 0 }}>
            {statusLabel(row.status)}
          </Tag>
          {activeIds.has(row.campaign_id) ? (
            <Tag color="green" style={{ marginInlineEnd: 0 }}>
              调度中
            </Tag>
          ) : null}
        </Space>
      ),
    },
    {
      title: '场景 / 线路组',
      key: 'scene',
      width: 180,
      render: (_v, row) => (
        <div style={{ fontSize: 12 }}>
          <div>{row.scenario_id || <span className="muted">未指定场景</span>}</div>
          <div className="muted">{row.line_group || '租户默认线路组'}</div>
        </div>
      ),
    },
    {
      title: '并发',
      dataIndex: 'concurrent_limit',
      width: 72,
      align: 'center',
      render: (_v, row) => <span className="mono">{row.concurrent_limit || 1}</span>,
    },
    {
      title: '计划 / 已拨 / 接通 / 成功',
      key: 'counters',
      width: 200,
      align: 'center',
      render: (_v, row) => (
        <span className="mono" style={{ fontSize: 12 }}>
          <span style={{ color: '#595959' }}>{row.total_count || 0}</span>
          <span style={{ color: '#d9d9d9' }}> / </span>
          <span style={{ color: '#1677ff' }}>{row.dialed_count || 0}</span>
          <span style={{ color: '#d9d9d9' }}> / </span>
          <span style={{ color: '#13c2c2' }}>{row.connected_count || 0}</span>
          <span style={{ color: '#d9d9d9' }}> / </span>
          <span style={{ color: '#389e0d' }}>{row.success_count || 0}</span>
        </span>
      ),
    },
    {
      title: '成功率',
      key: 'rate',
      width: 88,
      align: 'center',
      render: (_v, row) => {
        const rate = successRate(row)
        return (
          <span style={{ fontSize: 12, fontWeight: 500, color: rateColor(rate) }}>
            {rate.toFixed(1)}%
          </span>
        )
      },
    },
    {
      title: '时间窗',
      key: 'window',
      width: 130,
      align: 'center',
      render: (_v, row) => (
        <span className="mono" style={{ fontSize: 11 }}>
          {row.time_window_start && row.time_window_end
            ? `${row.time_window_start}-${row.time_window_end}`
            : '全天'}
        </span>
      ),
    },
    {
      title: '主叫号码',
      dataIndex: 'caller_id',
      width: 130,
      render: (_v, row) => <span className="mono">{row.caller_id || '—'}</span>,
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (_v, row) => <span className="muted">{fmtTime(row.updated_at)}</span>,
    },
    {
      title: '操作',
      key: 'actions',
      width: 220,
      align: 'right',
      fixed: 'right',
      render: (_v, row) => (
        <Space size={0} wrap>
          <Button
            type="link"
            size="small"
            icon={<PlayCircleOutlined />}
            loading={busyId === row.campaign_id}
            onClick={() => void startCampaign(row)}
          >
            启动
          </Button>
          <Button
            type="link"
            size="small"
            icon={<StopOutlined />}
            disabled={!activeIds.has(row.campaign_id)}
            onClick={() => stopCampaign(row)}
          >
            停止
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button
            type="link"
            size="small"
            danger
            icon={<DeleteOutlined />}
            onClick={() => removeCampaign(row)}
          >
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const activeColumns: ColumnsType<ActiveCampaign> = [
    {
      title: '任务',
      key: 'campaign_id',
      render: (_v, row) => (
        <div>
          <div style={{ fontWeight: 500 }}>{row.name || row.campaign_id}</div>
          <div className="mono" style={{ fontSize: 10, color: '#8c8c8c' }}>
            {row.campaign_id}
          </div>
        </div>
      ),
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 96,
      align: 'center',
      render: (_v, row) => <Tag color={statusColor(row.status)}>{statusLabel(row.status)}</Tag>,
    },
    {
      title: '在途',
      dataIndex: 'in_flight',
      width: 72,
      align: 'center',
      render: (_v, row) => <span className="mono">{row.in_flight ?? 0}</span>,
    },
    {
      title: '已拨',
      dataIndex: 'dialed',
      width: 72,
      align: 'center',
      render: (_v, row) => <span className="mono">{row.dialed ?? 0}</span>,
    },
    {
      title: '接通',
      dataIndex: 'connected',
      width: 72,
      align: 'center',
      render: (_v, row) => <span className="mono">{row.connected ?? 0}</span>,
    },
    {
      title: '并发上限',
      dataIndex: 'limit',
      width: 88,
      align: 'center',
      render: (_v, row) => <span className="mono">{row.limit ?? '—'}</span>,
    },
    {
      title: '最近错误',
      dataIndex: 'last_error',
      render: (_v, row) =>
        row.last_error ? (
          <span style={{ fontSize: 11, color: '#ff4d4f', wordBreak: 'break-all' }}>{row.last_error}</span>
        ) : (
          <span className="muted">—</span>
        ),
    },
  ]

  /* ---------------------------- 视图 ---------------------------- */

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      <Alert
        type="info"
        showIcon
        message="这是呼叫任务的快捷管理视图"
        description={
          <span>
            新建任务后还需要导入号码池才能启动；带号码导入、进度追踪与实时指标的四步向导请到
            <Link to="/campaign-monitor" style={{ marginLeft: 4 }}>
              任务监控
            </Link>
            页面。
          </span>
        }
      />

      <Row gutter={[12, 12]}>
        <Col xs={12} sm={8} xl={4}>
          <Card size="small">
            <Statistic title="任务总数" value={total} suffix="个" valueStyle={{ fontSize: 20 }} />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={5}>
          <Card size="small">
            <Statistic
              title="调度器中运行"
              value={active.length}
              valueStyle={{ fontSize: 20, color: '#389e0d' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={5}>
          <Card size="small">
            <Statistic
              title="本页已拨"
              value={stats.dialed}
              valueStyle={{ fontSize: 20, color: '#1677ff' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={5}>
          <Card size="small">
            <Statistic
              title="本页接通"
              value={stats.connected}
              valueStyle={{ fontSize: 20, color: '#13c2c2' }}
            />
          </Card>
        </Col>
        <Col xs={12} sm={8} xl={5}>
          <Card size="small">
            <Statistic
              title="本页成功率"
              value={stats.rate}
              precision={1}
              suffix="%"
              valueStyle={{ fontSize: 20, color: rateColor(stats.rate) }}
            />
          </Card>
        </Col>
      </Row>

      {!tenantId ? (
        <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" />
      ) : null}
      {err ? (
        <Alert
          type="error"
          showIcon
          closable
          message={`读取呼叫任务失败：${err}`}
          onClose={() => setErr('')}
        />
      ) : null}

      <Card
        size="small"
        title="呼叫任务列表"
        extra={
          <Space wrap size={8}>
            <Input
              allowClear
              size="small"
              prefix={<SearchOutlined />}
              placeholder="搜索任务（名称 / ID）"
              style={{ width: 220 }}
              value={search}
              onChange={(e) => setSearch(e.target.value)}
            />
            <Select
              allowClear
              size="small"
              style={{ width: 132 }}
              placeholder="全部状态"
              value={statusFilter || undefined}
              onChange={(v) => setStatusFilter(v || '')}
              options={STATUS_OPTIONS}
            />
            <Button
              size="small"
              icon={<ReloadOutlined />}
              loading={loading}
              onClick={() => void loadList()}
            >
              刷新
            </Button>
            <Button
              size="small"
              type="primary"
              icon={<PlusOutlined />}
              disabled={!dbase}
              onClick={openCreate}
            >
              新建任务
            </Button>
          </Space>
        }
      >
        <Table<CampaignRow>
          size="small"
          rowKey="campaign_id"
          loading={loading}
          columns={columns}
          dataSource={visible}
          scroll={{ x: 1480 }}
          locale={{
            emptyText: (
              <Empty
                image={Empty.PRESENTED_IMAGE_SIMPLE}
                description={
                  statusFilter
                    ? '当前页没有该状态的任务，可翻页或清空筛选'
                    : '暂无呼叫任务，点击「新建任务」创建'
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
            pageSizeOptions: ['10', '20', '50', '100'],
            showTotal: (t) => `共 ${t} 个任务`,
            onChange: (p, ps) => {
              setPage(ps === pageSize ? p : 1)
              setPageSize(ps)
            },
          }}
        />
        <Typography.Text type="secondary" style={{ fontSize: 11 }}>
          分页与总数走服务端；后端通用 CRUD 暂不支持状态过滤参数，状态筛选只作用于当前页数据。
        </Typography.Text>
      </Card>

      <Card
        size="small"
        title="调度器活跃任务"
        extra={
          <Space size={8}>
            <Typography.Text type="secondary" style={{ fontSize: 11 }}>
              GET /campaigns · 每 5 秒刷新
            </Typography.Text>
            <Button
              size="small"
              icon={<ReloadOutlined />}
              onClick={() => void loadActive()}
            >
              刷新
            </Button>
          </Space>
        }
      >
        {activeErr ? (
          <Alert
            type="warning"
            showIcon
            style={{ marginBottom: 8, fontSize: 12 }}
            message={`调度器不可用：${activeErr}`}
            description="通常是 nsbcd 侧未启用外呼调度器（CampaignSched 未注入），任务仍可在数据库中维护。"
          />
        ) : null}
        <Table<ActiveCampaign>
          size="small"
          rowKey="campaign_id"
          columns={activeColumns}
          dataSource={active}
          pagination={false}
          locale={{
            emptyText: (
              <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="调度器当前没有活跃任务" />
            ),
          }}
        />
      </Card>

      <Drawer
        open={open}
        width={640}
        forceRender
        title={editing ? `编辑呼叫任务 · ${editing.campaign_id}` : '新建呼叫任务'}
        onClose={() => setOpen(false)}
        extra={
          <Space>
            <Button onClick={() => setOpen(false)}>取消</Button>
            <Button type="primary" loading={saving} onClick={() => void submit()}>
              {editing ? '保存' : '创建'}
            </Button>
          </Space>
        }
      >
        <Form form={form} layout="vertical" size="small" initialValues={EMPTY_FORM}>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item
                name="campaign_id"
                label="任务 ID"
                extra="主键，创建后不可修改"
                rules={[{ required: true, message: '请输入任务 ID' }]}
              >
                <Input className="mono" disabled={!!editing} placeholder="cp-xxxx" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="name"
                label="任务名称"
                rules={[{ required: true, message: '请输入任务名称' }]}
              >
                <Input maxLength={64} placeholder="如 老客回访" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="display_name" label="展示名称" extra="留空则与任务名称一致">
                <Input maxLength={64} placeholder="对外展示名称" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="status" label="状态">
                <Select options={STATUS_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="scenario_id" label="对话场景" extra="scenarios 表的 scenario_id">
                <Input className="mono" placeholder="scenario-xxx" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="line_group" label="线路组" extra="留空使用租户默认线路组">
                <Input className="mono" placeholder="line-group-xxx" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="concurrent_limit" label="并发上限">
                <InputNumber style={{ width: '100%' }} min={1} max={500} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="priority" label="优先级">
                <InputNumber style={{ width: '100%' }} min={0} max={100} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="total_count" label="计划号码数">
                <InputNumber style={{ width: '100%' }} min={0} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="caller_id" label="主叫号码">
                <Input className="mono" placeholder="4001234567" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="voicemail_strategy" label="语音信箱策略">
                <Select options={VOICEMAIL_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="time_window_start"
                label="允许外呼开始时间"
                extra="HH:mm，留空为全天；多时段（含午休）请在任务监控页维护"
              >                <Input className="mono" placeholder="09:00" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="time_window_end" label="允许外呼结束时间" extra="HH:mm，可与开始时间跨夜">
                <Input className="mono" placeholder="18:00" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="dnc_enabled" label="DNC 黑名单过滤" valuePropName="checked">
                <Switch checkedChildren="开" unCheckedChildren="关" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="retry_max_attempts" label="失败重试次数">
                <InputNumber style={{ width: '100%' }} min={0} max={10} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="retry_intervals_min" label="重试间隔（分钟）">
                <Input className="mono" placeholder="5,30,120" />
              </Form.Item>
            </Col>
          </Row>

          <Alert
            type="info"
            showIcon
            style={{ fontSize: 12 }}
            message="启动与停止调用内存调度器端点"
            description="POST /campaigns/{id}/start 会把任务装载到调度器（不修改数据库状态）；号码池为空时启动会失败，请先去任务监控页导入号码。"
          />
        </Form>
      </Drawer>
    </Space>
  )
}
