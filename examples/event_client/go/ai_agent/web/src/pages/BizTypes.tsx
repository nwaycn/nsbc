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
  Modal,
  Row,
  Select,
  Space,
  Switch,
  Table,
  Tag,
  Tooltip,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  DeleteOutlined,
  EditOutlined,
  LinkOutlined,
  PlusOutlined,
  ReloadOutlined,
  SearchOutlined,
} from '@ant-design/icons'
import { Link } from 'react-router-dom'
import { api, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

/**
 * 业务类型管理 —— 「业务大类 → 业务细分」两级字典 + 治理维度。
 *
 * 设计要点：
 *  - 名称只描述行业/业务本身；营销/通知/催收/回访等语义放到「业务目的」维度，不再塞进名称
 *  - 细分编码是稳定锚点（edu.k12），path 由服务端按父级编码推导，供接口和权限判断
 *  - 合规敏感的（催收/医疗/政务/金融营销/未成年人）必须打合规等级 + 标签
 *  - 被话术模板引用的类型不能删，只能停用（后端 409 保护）
 *
 * 数据来自 /admin/v1/tenants/:tid/biz-types（专用接口，非通用 CRUD）。
 */
interface BizTypeRow {
  biz_id: string
  tenant_id?: string | null
  name: string
  parent_id?: string | null
  level?: number | null
  code?: string | null
  path?: string | null
  direction?: string | null
  purpose?: string | null
  is_marketing?: boolean | null
  need_consent?: boolean | null
  compliance_level?: string | null
  tags?: string[] | null
  channels?: string[] | null
  call_window?: string | null
  max_calls_per_day?: number | null
  redial_interval_min?: number | null
  optout_policy?: string | null
  default_transfer?: string | null
  fallback_strategy?: string | null
  scope?: string | null
  sort_order?: number | null
  enabled?: boolean | null
  remark?: string | null
  ref_count?: number | null
  created_at?: string | null
  updated_at?: string | null
  children?: BizTypeRow[]
}

interface BizTypeForm {
  parent_id?: string
  name: string
  code?: string
  direction: string
  purpose?: string
  is_marketing: boolean
  need_consent: boolean
  compliance_level: string
  tags?: string[]
  channels: string[]
  call_window?: string
  max_calls_per_day: number
  redial_interval_min: number
  optout_policy: string
  fallback_strategy: string
  default_transfer?: string
  sort_order: number
  enabled: boolean
  remark?: string
}

interface ScenarioRefRow {
  scenario_id: string
  name: string
  display_name?: string | null
  kind?: string | null
  mode?: string | null
  biz_category?: string | null
  biz_grade?: string | null
  enabled?: boolean | null
  updated_at?: string | null
}

interface Option {
  value: string
  label: string
}

const DIRECTION_OPTIONS: Option[] = [
  { value: 'outbound', label: '外呼' },
  { value: 'inbound', label: '呼入' },
  { value: 'both', label: '呼入 + 外呼' },
]

const PURPOSE_OPTIONS: Option[] = [
  { value: 'marketing', label: '营销' },
  { value: 'notify', label: '通知' },
  { value: 'callback', label: '回访' },
  { value: 'invite', label: '邀约' },
  { value: 'collection', label: '催收' },
  { value: 'survey', label: '调查' },
  { value: 'service', label: '客服' },
]

const COMPLIANCE_OPTIONS: Option[] = [
  { value: 'low', label: '低' },
  { value: 'medium', label: '中' },
  { value: 'high', label: '高（强监管）' },
]

const CHANNEL_OPTIONS: Option[] = [
  { value: 'voice', label: '语音' },
  { value: 'sms', label: '短信' },
  { value: 'wechat', label: '微信' },
  { value: 'human', label: '人工' },
]

const OPTOUT_OPTIONS: Option[] = [
  { value: 'global', label: '全局退订/拒呼名单' },
  { value: 'category', label: '按本业务类型退订' },
  { value: 'none', label: '不校验（仅通知类）' },
]

const FALLBACK_OPTIONS: Option[] = [
  { value: 'transfer', label: '转人工' },
  { value: 'hangup', label: '礼貌结束' },
  { value: 'callback', label: '预约回拨' },
]

/** 合规/敏感标签预设（Select mode=tags，仍可自由输入） */
const TAG_OPTIONS: Option[] = [
  { value: '催收', label: '催收' },
  { value: '金融', label: '金融' },
  { value: '医疗', label: '医疗' },
  { value: '政务', label: '政务' },
  { value: '未成年人', label: '未成年人' },
  { value: '反欺诈', label: '反欺诈' },
  { value: '账号安全', label: '账号安全' },
  { value: '应急', label: '应急' },
  { value: '投诉', label: '投诉' },
  { value: '退订', label: '退订' },
  { value: '欠费', label: '欠费' },
  { value: '公益', label: '公益' },
  { value: '呼入', label: '呼入' },
]

const LEVEL_OPTIONS = [
  { value: 1, label: '业务大类' },
  { value: 2, label: '业务细分' },
]

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

function purposeColor(value?: string | null): string {
  switch (value) {
    case 'marketing':
      return 'magenta'
    case 'collection':
      return 'red'
    case 'notify':
      return 'blue'
    case 'callback':
      return 'cyan'
    case 'invite':
      return 'purple'
    case 'survey':
      return 'gold'
    case 'service':
      return 'green'
    default:
      return 'default'
  }
}

function complianceColor(value?: string | null): string {
  if (value === 'high') return 'red'
  if (value === 'medium') return 'orange'
  return 'green'
}

export default function BizTypes() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<BizTypeForm>()
  const base = tenantId ? `${tenantBase(tenantId)}/biz-types` : ''

  const [rows, setRows] = useState<BizTypeRow[]>([])
  const [loading, setLoading] = useState(false)
  const [saving, setSaving] = useState(false)
  const [err, setErr] = useState('')

  const [search, setSearch] = useState('')
  const [levelFilter, setLevelFilter] = useState<number | undefined>(undefined)
  const [directionFilter, setDirectionFilter] = useState<string | undefined>(undefined)
  const [purposeFilter, setPurposeFilter] = useState<string | undefined>(undefined)
  const [complianceFilter, setComplianceFilter] = useState<string | undefined>(undefined)
  const [marketingFilter, setMarketingFilter] = useState<'yes' | 'no' | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<BizTypeRow | null>(null)
  /** 展开的大类（默认全展开，数据异步加载完成后回填） */
  const [expandedKeys, setExpandedKeys] = useState<string[]>([])

  const [refsOpen, setRefsOpen] = useState(false)
  const [refsLoading, setRefsLoading] = useState(false)
  const [refsTarget, setRefsTarget] = useState<BizTypeRow | null>(null)
  const [refsRows, setRefsRows] = useState<ScenarioRefRow[]>([])

  /** 字典规模很小（大类 + 细分 < 200），一次拉全量后本地过滤 / 组树 */
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<{ items: BizTypeRow[] }>(base)
      const items = res.items || []
      setRows(items)
      setExpandedKeys(items.filter((r) => !r.parent_id).map((r) => r.biz_id))
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载业务类型失败')
    } finally {
      setLoading(false)
    }
  }, [base])

  useEffect(() => {
    void load()
  }, [load])

  const categoryRows = useMemo(
    () => rows.filter((r) => !r.parent_id).sort((a, b) => (a.sort_order || 0) - (b.sort_order || 0)),
    [rows],
  )

  const categoryOptions = useMemo(
    () => categoryRows.map((r) => ({ value: r.biz_id, label: `${r.name}${r.code ? `（${r.code}）` : ''}` })),
    [categoryRows],
  )

  /** 单行是否命中筛选条件 */
  const matchRow = useCallback(
    (r: BizTypeRow) => {
      if (levelFilter && Number(r.level ?? 1) !== levelFilter) return false
      if (directionFilter && r.direction !== directionFilter) return false
      if (purposeFilter && r.purpose !== purposeFilter) return false
      if (complianceFilter && (r.compliance_level || 'low') !== complianceFilter) return false
      if (marketingFilter === 'yes' && !r.is_marketing) return false
      if (marketingFilter === 'no' && r.is_marketing) return false
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      const q = search.trim().toLowerCase()
      if (!q) return true
      const hay = `${r.name} ${r.code || ''} ${r.path || ''} ${r.remark || ''} ${(r.tags || []).join(' ')}`
      return hay.toLowerCase().includes(q)
    },
    [search, levelFilter, directionFilter, purposeFilter, complianceFilter, marketingFilter, statusFilter],
  )

  /** 组树：大类命中或其下任一细分命中就保留大类 */
  const treeData = useMemo(() => {
    const byParent = new Map<string, BizTypeRow[]>()
    rows.forEach((r) => {
      if (!r.parent_id) return
      const list = byParent.get(r.parent_id) || []
      list.push(r)
      byParent.set(r.parent_id, list)
    })
    const out: BizTypeRow[] = []
    categoryRows.forEach((cat) => {
      const children = (byParent.get(cat.biz_id) || []).filter(matchRow)
      const catHit = matchRow(cat)
      if (!catHit && children.length === 0) return
      // 只筛细分时，大类行不显示（保留层级但不占位会丢上下文，这里保留映入）
      if (levelFilter === 2) {
        if (children.length > 0) out.push({ ...cat, children })
        return
      }
      out.push({ ...cat, children })
    })
    return out
  }, [categoryRows, rows, matchRow, levelFilter])

  const stats = useMemo(() => {
    const cats = rows.filter((r) => !r.parent_id).length
    const subs = rows.length - cats
    const referenced = rows.filter((r) => (r.ref_count || 0) > 0).length
    const highRisk = rows.filter((r) => r.compliance_level === 'high').length
    return { cats, subs, referenced, highRisk }
  }, [rows])

  const defaultFormValues = (): Partial<BizTypeForm> => ({
    parent_id: undefined,
    name: '',
    code: '',
    direction: 'outbound',
    purpose: 'notify',
    is_marketing: false,
    need_consent: false,
    compliance_level: 'low',
    tags: [],
    channels: ['voice'],
    call_window: '09:00-20:00',
    max_calls_per_day: 3,
    redial_interval_min: 240,
    optout_policy: 'global',
    fallback_strategy: 'transfer',
    default_transfer: '',
    sort_order: 100,
    enabled: true,
    remark: '',
  })

  const openCreate = (parentId?: string) => {
    setEditing(null)
    form.resetFields()
    const parent = parentId ? categoryRows.find((r) => r.biz_id === parentId) : undefined
    form.setFieldsValue({
      ...defaultFormValues(),
      parent_id: parentId,
      // 建细分时继承父级的治理默认值，减少重复填写
      direction: parent?.direction || 'outbound',
      purpose: parent?.purpose || 'notify',
      compliance_level: parent?.compliance_level || 'low',
      tags: parent?.tags || [],
      channels: parent?.channels?.length ? parent.channels : ['voice'],
      call_window: parent?.call_window || '09:00-20:00',
      code: parent?.code ? `${parent.code}.` : '',
    })
    setOpen(true)
  }

  const openEdit = (row: BizTypeRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      parent_id: row.parent_id || undefined,
      name: row.name || '',
      code: row.code || '',
      direction: row.direction || 'outbound',
      purpose: row.purpose || 'notify',
      is_marketing: !!row.is_marketing,
      need_consent: row.need_consent !== false,
      compliance_level: row.compliance_level || 'low',
      tags: row.tags || [],
      channels: row.channels?.length ? row.channels : ['voice'],
      call_window: row.call_window || '',
      max_calls_per_day: row.max_calls_per_day ?? 3,
      redial_interval_min: row.redial_interval_min ?? 240,
      optout_policy: row.optout_policy || 'global',
      fallback_strategy: row.fallback_strategy || 'transfer',
      default_transfer: row.default_transfer || '',
      sort_order: row.sort_order ?? 100,
      enabled: row.enabled !== false,
      remark: row.remark || '',
    })
    setOpen(true)
  }

  const submit = async () => {
    if (!base) return
    let values: BizTypeForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    const payload = {
      name: values.name.trim(),
      parent_id: values.parent_id || null,
      code: (values.code || '').trim() || null,
      direction: values.direction,
      purpose: values.purpose || null,
      is_marketing: !!values.is_marketing,
      need_consent: !!values.need_consent,
      compliance_level: values.compliance_level,
      tags: values.tags || [],
      channels: values.channels || ['voice'],
      call_window: (values.call_window || '').trim() || null,
      max_calls_per_day: Number(values.max_calls_per_day) || 3,
      redial_interval_min: Number(values.redial_interval_min) || 240,
      optout_policy: values.optout_policy,
      fallback_strategy: values.fallback_strategy,
      default_transfer: (values.default_transfer || '').trim() || null,
      sort_order: Number(values.sort_order) || 100,
      enabled: !!values.enabled,
      remark: values.remark || '',
    }
    setSaving(true)
    try {
      if (editing) {
        await api.put(`${base}/${encodeURIComponent(editing.biz_id)}`, payload)
        message.success('已保存')
      } else {
        await api.post(base, payload)
        message.success('已创建')
      }
      setOpen(false)
      setEditing(null)
      await load()
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setSaving(false)
    }
  }

  const toggleEnabled = async (row: BizTypeRow, enabled: boolean) => {
    try {
      await api.post(`${base}/${encodeURIComponent(row.biz_id)}/enabled`, { enabled })
      message.success(enabled ? '已启用' : '已停用')
      await load()
    } catch (e) {
      message.error((e as Error).message || '操作失败')
    }
  }

  const remove = (row: BizTypeRow) => {
    const children = rows.filter((r) => r.parent_id === row.biz_id)
    modal.confirm({
      title: `删除「${row.name}」？`,
      content: (row.ref_count || 0) > 0
        ? `该类型已被 ${row.ref_count} 个话术模板引用，删除会被拒绝，建议改为「停用」。`
        : children.length
          ? `该大类下还有 ${children.length} 个细分，需先删除细分。`
          : '删除后不可恢复；历史场景里已选的值不受影响，但下拉不再出现该选项。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/${encodeURIComponent(row.biz_id)}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const openRefs = async (row: BizTypeRow) => {
    setRefsTarget(row)
    setRefsRows([])
    setRefsOpen(true)
    setRefsLoading(true)
    try {
      const res = await api.get<{ items: ScenarioRefRow[] }>(
        `${base}/${encodeURIComponent(row.biz_id)}/refs`,
      )
      setRefsRows(res.items || [])
    } catch (e) {
      message.error((e as Error).message || '加载引用失败')
    } finally {
      setRefsLoading(false)
    }
  }

  const columns: ColumnsType<BizTypeRow> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 200,
      render: (_: unknown, row) => (
        <Space direction="vertical" size={0}>
          <span style={{ fontWeight: row.parent_id ? 400 : 600 }}>{row.name}</span>
          {row.scope === 'system' ? <span className="muted">系统预置</span> : null}
        </Space>
      ),
    },
    {
      title: '编码 / 路径',
      dataIndex: 'code',
      width: 160,
      render: (_: unknown, row) => (
        <Space direction="vertical" size={0}>
          {row.code ? <span className="mono">{row.code}</span> : <span className="muted">未编码</span>}
          {row.path && row.path !== row.code ? <span className="muted mono">{row.path}</span> : null}
        </Space>
      ),
    },
    {
      title: '方向',
      dataIndex: 'direction',
      width: 100,
      render: (_: unknown, row) =>
        row.direction === 'inbound' ? (
          <Tag color="cyan">呼入</Tag>
        ) : row.direction === 'both' ? (
          <Tag color="blue">双向</Tag>
        ) : (
          <Tag>外呼</Tag>
        ),
    },
    {
      title: '业务目的',
      dataIndex: 'purpose',
      width: 100,
      render: (_: unknown, row) =>
        row.purpose ? <Tag color={purposeColor(row.purpose)}>{labelOf(PURPOSE_OPTIONS, row.purpose)}</Tag> : '—',
    },
    {
      title: '营销 / 授权',
      dataIndex: 'is_marketing',
      width: 120,
      render: (_: unknown, row) => (
        <Space size={4} wrap>
          {row.is_marketing ? <Tag color="magenta">营销</Tag> : <Tag>非营销</Tag>}
          {row.need_consent ? <Tag color="orange">需授权</Tag> : <Tag>免授权</Tag>}
        </Space>
      ),
    },
    {
      title: '合规',
      dataIndex: 'compliance_level',
      width: 170,
      render: (_: unknown, row) => (
        <Space size={4} wrap>
          <Tag color={complianceColor(row.compliance_level)}>
            {labelOf(COMPLIANCE_OPTIONS, row.compliance_level || 'low')}
          </Tag>
          {(row.tags || []).map((t) => (
            <Tag key={t} color="volcano">
              {t}
            </Tag>
          ))}
        </Space>
      ),
    },
    {
      title: '渠道',
      dataIndex: 'channels',
      width: 140,
      render: (_: unknown, row) => (
        <Space size={4} wrap>
          {(row.channels || []).map((c) => (
            <Tag key={c}>{labelOf(CHANNEL_OPTIONS, c)}</Tag>
          ))}
        </Space>
      ),
    },
    {
      title: '时段 / 频次',
      dataIndex: 'call_window',
      width: 150,
      render: (_: unknown, row) => (
        <Space direction="vertical" size={0}>
          <span className="mono">{row.call_window || '—'}</span>
          <span className="muted">
            {row.max_calls_per_day ?? 3} 次/天 · 间隔 {row.redial_interval_min ?? 240} 分
          </span>
        </Space>
      ),
    },
    {
      title: '引用',
      dataIndex: 'ref_count',
      width: 90,
      align: 'center',
      render: (_: unknown, row) =>
        (row.ref_count || 0) > 0 ? (
          <Tooltip title="查看引用了该业务类型的话术模板">
            <Button type="link" size="small" onClick={() => void openRefs(row)}>
              {row.ref_count} 个
            </Button>
          </Tooltip>
        ) : (
          <span className="muted">0</span>
        ),
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 80,
      render: (_: unknown, row) =>
        row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>,
    },
    {
      title: '操作',
      width: 250,
      fixed: 'right',
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          {!row.parent_id ? (
            <Button type="link" size="small" icon={<PlusOutlined />} onClick={() => openCreate(row.biz_id)}>
              加细分
            </Button>
          ) : null}
          <Button type="link" size="small" onClick={() => void toggleEnabled(row, row.enabled === false)}>
            {row.enabled === false ? '启用' : '停用'}
          </Button>
          <Button type="link" size="small" icon={<LinkOutlined />} onClick={() => void openRefs(row)}>
            引用
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const refColumns: ColumnsType<ScenarioRefRow> = [
    {
      title: '话术模板',
      dataIndex: 'display_name',
      render: (_: unknown, row) => row.display_name || row.name || row.scenario_id,
    },
    { title: '类型', dataIndex: 'kind', width: 120 },
    { title: '业务大类', dataIndex: 'biz_category', width: 130, render: (v) => v || '—' },
    { title: '业务细分', dataIndex: 'biz_grade', width: 130, render: (v) => v || '—' },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 80,
      render: (_: unknown, row) =>
        row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>,
    },
  ]

  const editingHasChildren = !!editing && rows.some((r) => r.parent_id === editing.biz_id)

  return (
    <Card size="small" bordered={false}>
      <Space wrap size={8} style={{ marginBottom: 8 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索名称 / 编码 / 标签 / 备注"
          style={{ width: 240 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="层级"
          style={{ width: 120 }}
          value={levelFilter}
          onChange={(v: number | undefined) => setLevelFilter(v)}
          options={LEVEL_OPTIONS}
        />
        <Select
          allowClear
          placeholder="呼入/外呼"
          style={{ width: 130 }}
          value={directionFilter}
          onChange={(v: string | undefined) => setDirectionFilter(v)}
          options={DIRECTION_OPTIONS}
        />
        <Select
          allowClear
          placeholder="业务目的"
          style={{ width: 120 }}
          value={purposeFilter}
          onChange={(v: string | undefined) => setPurposeFilter(v)}
          options={PURPOSE_OPTIONS}
        />
        <Select
          allowClear
          placeholder="合规等级"
          style={{ width: 130 }}
          value={complianceFilter}
          onChange={(v: string | undefined) => setComplianceFilter(v)}
          options={COMPLIANCE_OPTIONS}
        />
        <Select
          allowClear
          placeholder="是否营销"
          style={{ width: 110 }}
          value={marketingFilter}
          onChange={(v: 'yes' | 'no' | undefined) => setMarketingFilter(v)}
          options={[
            { value: 'yes', label: '营销' },
            { value: 'no', label: '非营销' },
          ]}
        />
        <Select
          allowClear
          placeholder="状态"
          style={{ width: 100 }}
          value={statusFilter}
          onChange={(v: 'enabled' | 'disabled' | undefined) => setStatusFilter(v)}
          options={[
            { value: 'enabled', label: '启用' },
            { value: 'disabled', label: '停用' },
          ]}
        />
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={() => openCreate()}>
          新建业务大类
        </Button>
      </Space>

      <div className="muted" style={{ marginBottom: 8 }}>
        共 {stats.cats} 个大类 / {stats.subs} 个细分，被话术模板引用 {stats.referenced} 个，高合规 {stats.highRisk} 个；
        场景管理里的「业务大类 / 业务细分」下拉即取自本页。被引用或带细分的类型不能删，请用「停用」。
      </div>

      {!base && (
        <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />
      )}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<BizTypeRow>
        size="small"
        rowKey="biz_id"
        loading={loading}
        columns={columns}
        dataSource={treeData}
        pagination={false}
        scroll={{ x: 1500 }}
        expandable={{
          expandedRowKeys: expandedKeys,
          onExpandedRowsChange: (keys) => setExpandedKeys(keys as string[]),
        }}
        locale={{
          emptyText: (
            <Empty description="暂无业务类型，点击「新建业务大类」创建（建好大类后可在操作列「加细分」）" />
          ),
        }}
      />

      <Modal
        open={open}
        title={editing ? `编辑业务类型 · ${editing.name}` : '新建业务类型'}
        onCancel={() => setOpen(false)}
        onOk={() => void submit()}
        confirmLoading={saving}
        okText="保存"
        cancelText="取消"
        width={760}
        destroyOnClose
      >
        <Form form={form} layout="vertical" size="small" style={{ paddingTop: 8 }}>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item
                name="parent_id"
                label="上级大类"
                extra={editingHasChildren ? '该大类下已有细分，不能改成细分' : '留空 = 业务大类；选择大类 = 该大类下的业务细分'}
              >
                <Select
                  allowClear
                  showSearch
                  optionFilterProp="label"
                  placeholder="留空（作为业务大类）"
                  disabled={editingHasChildren}
                  options={categoryOptions.filter((o) => o.value !== editing?.biz_id)}
                />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="name" label="名称" rules={[{ required: true, message: '请输入名称' }]}>
                <Input maxLength={64} placeholder="如：教育培训 / K12 辅导" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="code"
                label="编码"
                extra="大类用 edu；细分用父级编码.细分，如 edu.k12（编码唯一，供接口/统计引用）"
              >
                <Input maxLength={64} placeholder="edu / edu.k12" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="direction" label="业务方向">
                <Select options={DIRECTION_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="purpose" label="业务目的">
                <Select allowClear options={PURPOSE_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="is_marketing" label="是否营销" valuePropName="checked">
                <Switch checkedChildren="营销" unCheckedChildren="非营销" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="need_consent" label="是否需授权" valuePropName="checked">
                <Switch checkedChildren="需授权" unCheckedChildren="免授权" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="compliance_level" label="合规等级">
                <Select options={COMPLIANCE_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="tags" label="合规 / 敏感标签" extra="催收、医疗、政务、金融、未成年人等必须打标">
                <Select mode="tags" options={TAG_OPTIONS} placeholder="选择或输入标签" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="channels" label="可用渠道">
                <Select mode="multiple" options={CHANNEL_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="call_window" label="默认外呼时段" extra="24 小时制，如 09:00-20:00">
                <Input maxLength={32} placeholder="09:00-20:00" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="max_calls_per_day" label="每天最多呼叫">
                <InputNumber style={{ width: '100%' }} min={1} max={20} addonAfter="次" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="redial_interval_min" label="重呼间隔">
                <InputNumber style={{ width: '100%' }} min={0} max={10080} addonAfter="分钟" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="optout_policy" label="退订 / 拒呼策略">
                <Select options={OPTOUT_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="fallback_strategy" label="兜底策略">
                <Select options={FALLBACK_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="default_transfer" label="默认转人工目标" extra="座席组 / 分机，可留空">
                <Input maxLength={64} placeholder="如：客服一组 / 8001" />
              </Form.Item>
            </Col>
            <Col span={4}>
              <Form.Item name="sort_order" label="排序">
                <InputNumber style={{ width: '100%' }} min={0} max={9999} />
              </Form.Item>
            </Col>
            <Col span={4}>
              <Form.Item name="enabled" label="启用" valuePropName="checked">
                <Switch checkedChildren="启用" unCheckedChildren="停用" />
              </Form.Item>
            </Col>
          </Row>
          <Form.Item name="remark" label="备注">
            <Input.TextArea rows={2} maxLength={256} placeholder="这个业务类型的说明（可选）" />
          </Form.Item>
        </Form>
      </Modal>

      <Drawer
        open={refsOpen}
        width={720}
        title={`引用「${refsTarget?.name || ''}」的话术模板`}
        onClose={() => setRefsOpen(false)}
        extra={
          <Link to="/scenes" onClick={() => setRefsOpen(false)}>
            去场景管理
          </Link>
        }
      >
        <Table<ScenarioRefRow>
          size="small"
          rowKey="scenario_id"
          loading={refsLoading}
          columns={refColumns}
          dataSource={refsRows}
          pagination={false}
          locale={{ emptyText: <Empty description="还没有话术模板引用该业务类型" /> }}
        />
      </Drawer>
    </Card>
  )
}
