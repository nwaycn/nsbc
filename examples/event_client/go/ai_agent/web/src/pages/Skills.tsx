import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Checkbox,
  Col,
  Divider,
  Drawer,
  Empty,
  Form,
  Input,
  InputNumber,
  Row,
  Select,
  Slider,
  Space,
  Switch,
  Table,
  Tag,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  ArrowLeftOutlined,
  CopyOutlined,
  DeleteOutlined,
  EditOutlined,
  HistoryOutlined,
  ImportOutlined,
  LinkOutlined,
  PlusOutlined,
  ReloadOutlined,
  RobotOutlined,
  SaveOutlined,
  SearchOutlined,
} from '@ant-design/icons'
import { Link, useSearchParams } from 'react-router-dom'
import { api, dbBase } from '../lib/api'
import { aiGenApi, bindingApi, samplesApi, skillsApi } from '../lib/aiAssets'
import type { SkillVersion } from '../lib/aiAssets'
import { useTenantId } from '../lib/auth'

/** 技能行（后端 skills 表：主键 skill_id，租户级） */
interface SkillRow {
  skill_id: string
  tenant_id?: string | null
  name: string
  display_name?: string | null
  version?: number | null
  description?: string | null
  category?: string | null
  system_prompt?: string | null
  /** TEXT[] 列 */
  trigger_words?: string[] | null
  trigger_pattern?: string | null
  overflow_check_llm?: boolean | null
  transfer_to?: string | null
  transfer_to_skill_id?: string | null
  confidence_threshold?: number | null
  priority?: number | null
  max_duration_sec?: number | null
  enabled?: boolean | null
  /** manual | ai | imported（后端 origin 列） */
  origin?: string | null
  created_at?: string | null
  updated_at?: string | null
}

interface SkillForm {
  name: string
  display_name?: string
  description?: string
  category: string
  priority: number
  enabled: boolean
  system_prompt: string
  trigger_words?: string[]
  trigger_pattern?: string
  confidence_threshold: number
  transfer_to_skill_id?: string
  transfer_to?: string
  max_duration_sec: number
  overflow_check_llm: boolean
  version: number
}

interface Option {
  value: string
  label: string
}

const CATEGORY_OPTIONS: Option[] = [
  { value: 'general', label: '通用对话' },
  { value: 'greeting', label: '开场问候' },
  { value: 'faq', label: '常见问题' },
  { value: 'order', label: '订单/物流' },
  { value: 'refund', label: '退款售后' },
  { value: 'transfer', label: '转人工' },
  { value: 'farewell', label: '结束告别' },
  { value: 'emergency', label: '应急兜底' },
]

const TRANSFER_OPTIONS: Option[] = [
  { value: 'agent', label: '真人客服' },
  { value: 'supervisor', label: '主管' },
  { value: 'voicemail', label: '语音信箱' },
  { value: 'hangup', label: '直接挂断' },
]

const DEFAULT_PROMPT = `你是一个专业的客服助手，热情、礼貌、高效。

## 角色
...

## 回答风格
...`

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

/** scenarios.skills 是 JSONB：可能是字符串数组，也可能是 {skill_id} 对象数组 */
function parseSkillIds(raw: unknown): string[] {
  let arr: unknown = raw
  if (typeof raw === 'string') {
    try {
      arr = JSON.parse(raw)
    } catch {
      arr = []
    }
  }
  if (!Array.isArray(arr)) return []
  const out: string[] = []
  arr.forEach((item) => {
    if (typeof item === 'string' && item) out.push(item)
    else if (item && typeof item === 'object' && typeof (item as { skill_id?: unknown }).skill_id === 'string') {
      out.push((item as { skill_id: string }).skill_id)
    }
  })
  return out
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

export default function Skills() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<SkillForm>()
  const [searchParams] = useSearchParams()

  const base = tenantId ? dbBase(tenantId) : ''
  /** 场景上下文：从「场景管理」行的「技能」按钮进入时带 ?scenario=xxx */
  const scenarioId = searchParams.get('scenario') || ''

  const [rows, setRows] = useState<SkillRow[]>([])
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [category, setCategory] = useState<string | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  /** 场景信息 + 已绑定技能集合（scenarios.skills JSONB） */
  const [scenarioName, setScenarioName] = useState('')
  const [boundIds, setBoundIds] = useState<string[]>([])
  // 技能随场景：从场景进入时默认只看本场景已绑定的技能，避免混入其它场景/公共技能
  const [onlyBound, setOnlyBound] = useState(!!scenarioId)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<SkillRow | null>(null)
  const [saving, setSaving] = useState(false)
  // 样例导入
  const [importingSample, setImportingSample] = useState(false)
  // AI 生成技能草稿
  const [aiOutline, setAiOutline] = useState('')
  const [aiLoading, setAiLoading] = useState(false)

  // ===== 列表：业务端点（PG 为唯一数据源，含平台级技能）；分页在前端做 =====
  const load = useCallback(async () => {
    if (!tenantId) return
    setLoading(true)
    setErr('')
    try {
      const res = await skillsApi.list(tenantId)
      const flat = (res.skills || []).map((it) => it.skill)
      setRows(flat)
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载技能列表失败')
    } finally {
      setLoading(false)
    }
  }, [tenantId])

  useEffect(() => {
    void load()
  }, [load])

  // ===== 样例导入（P1 §H）：一键预置上海宁卫客服的技能+知识库+文档+FAQ =====
  const applySample = async () => {
    if (!tenantId) return
    setImportingSample(true)
    try {
      const res = await samplesApi.apply(tenantId, scenarioId || undefined)
      message.success(res.message || `导入完成：新建 ${res.created}，跳过 ${res.skipped}`)
      await load()
    } catch (e) {
      message.error((e as Error).message || '导入样例失败')
    } finally {
      setImportingSample(false)
    }
  }

  // ===== AI 生成技能草稿：回填表单，由人审计修改后再保存 =====
  const generateSkillDraft = async () => {
    if (!tenantId || !aiOutline.trim()) return
    setAiLoading(true)
    try {
      const res = await aiGenApi.generateFullSkill(tenantId, aiOutline.trim(), form.getFieldValue('display_name'))
      if (!res.skill) {
        message.warning(res.note || 'AI 未返回可解析的技能草稿，请重试或手工填写')
        return
      }
      const s = res.skill
      form.setFieldsValue({
        display_name: s.display_name || form.getFieldValue('display_name'),
        description: s.description || '',
        category: s.category || 'general',
        system_prompt: s.system_prompt || '',
        trigger_words: Array.isArray(s.trigger_words) ? s.trigger_words : [],
        priority: typeof s.priority === 'number' ? s.priority : 100,
        confidence_threshold: typeof s.confidence_threshold === 'number' ? s.confidence_threshold : 0.6,
      })
      if (!form.getFieldValue('name')) {
        form.setFieldsValue({ name: `skill_${Date.now().toString(36)}` })
      }
      message.success('AI 草稿已填入表单，请核对修改后保存')
    } catch (e) {
      message.error((e as Error).message || 'AI 生成失败')
    } finally {
      setAiLoading(false)
    }
  }

  // ===== 场景上下文：读场景详情拿到已绑定技能 =====
  useEffect(() => {
    if (!base || !scenarioId) {
      setScenarioName('')
      setBoundIds([])
      return
    }
    api
      .get<{ scenario_id: string; name?: string | null; display_name?: string | null; skills?: unknown }>(
        `${base}/scenarios/${encodeURIComponent(scenarioId)}`,
      )
      .then((sc) => {
        setScenarioName(sc.display_name || sc.name || sc.scenario_id)
        setBoundIds(parseSkillIds(sc.skills))
      })
      .catch(() => {
        setScenarioName(scenarioId)
        setBoundIds([])
      })
  }, [base, scenarioId])

  /** 绑定/解绑：走原子端点（bind/unbind），后端保证归属校验 + ≤5 + 热重载 */
  const [bindingId, setBindingId] = useState('')
  const toggleBind = async (row: SkillRow) => {
    if (!tenantId || !scenarioId || bindingId) return
    const bound = boundIds.includes(row.skill_id)
    setBindingId(row.skill_id)
    try {
      const res = bound
        ? await bindingApi.unbind(tenantId, scenarioId, row.skill_id)
        : await bindingApi.bind(tenantId, scenarioId, row.skill_id)
      setBoundIds(res.skills || [])
      message.success(bound ? '已解绑' : '已绑定到当前场景')
    } catch (e) {
      message.error((e as Error).message || '绑定失败')
    } finally {
      setBindingId('')
    }
  }

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (category && r.category !== category) return false
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (scenarioId && onlyBound && !boundIds.includes(r.skill_id)) return false
      if (!q) return true
      return `${r.display_name || ''} ${r.name || ''} ${r.description || ''} ${r.skill_id} ${(r.trigger_words || []).join(' ')}`
        .toLowerCase()
        .includes(q)
    })
  }, [rows, search, category, statusFilter, scenarioId, onlyBound, boundIds])

  /** 溢出去向的技能候选：排除自己 */
  const otherSkillOptions = useMemo(
    () =>
      rows
        .filter((r) => r.skill_id !== editing?.skill_id)
        .map((r) => ({ value: r.skill_id, label: r.display_name || r.name || r.skill_id })),
    [rows, editing],
  )

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: `skill_${Date.now().toString(36)}`,
      display_name: '新建话术技能',
      description: '',
      category: 'general',
      priority: 50,
      enabled: true,
      system_prompt: DEFAULT_PROMPT,
      trigger_words: [],
      trigger_pattern: '',
      confidence_threshold: 0.7,
      transfer_to_skill_id: undefined,
      transfer_to: undefined,
      max_duration_sec: 120,
      overflow_check_llm: false,
      version: 1,
    })
    setOpen(true)
  }

  const openEdit = (row: SkillRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name || '',
      display_name: row.display_name || '',
      description: row.description || '',
      category: row.category || 'general',
      priority: row.priority ?? 50,
      enabled: row.enabled !== false,
      system_prompt: row.system_prompt || '',
      trigger_words: row.trigger_words || [],
      trigger_pattern: row.trigger_pattern || '',
      confidence_threshold: row.confidence_threshold ?? 0.7,
      transfer_to_skill_id: row.transfer_to_skill_id || undefined,
      transfer_to: row.transfer_to || undefined,
      max_duration_sec: row.max_duration_sec ?? 120,
      overflow_check_llm: row.overflow_check_llm === true,
      version: row.version ?? 1,
    })
    setOpen(true)
  }

  // ===== 保存：业务端点（事务内 version+1 并写 skill_versions 快照） =====
  const submit = async () => {
    if (!tenantId) return
    let values: SkillForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    const payload = () => ({
      name: (values.name || '').trim(),
      display_name: (values.display_name || '').trim() || (values.name || '').trim(),
      description: values.description || '',
      category: values.category,
      system_prompt: values.system_prompt || '',
      trigger_words: values.trigger_words || [],
      trigger_pattern: values.trigger_pattern || null,
      overflow_check_llm: !!values.overflow_check_llm,
      transfer_to: values.transfer_to || null,
      transfer_to_skill_id: values.transfer_to_skill_id || null,
      confidence_threshold: values.confidence_threshold ?? 0.7,
      priority: values.priority ?? 50,
      max_duration_sec: values.max_duration_sec ?? 120,
      enabled: !!values.enabled,
    })

    setSaving(true)
    try {
      if (editing) {
        const saved = await skillsApi.update(tenantId, editing.skill_id, payload())
        message.success(`技能已保存（v${saved.version ?? (editing.version ?? 1) + 1}）`)
      } else {
        const created = await skillsApi.create(tenantId, payload())
        // 场景上下文中新建技能 → 自动绑定（后端端点保证 ≤5 与归属校验）
        if (scenarioId && boundIds.length < 5) {
          try {
            const res = await bindingApi.bind(tenantId, scenarioId, created.skill_id)
            setBoundIds(res.skills || [])
          } catch {
            message.warning('技能已创建，但自动绑定到场景失败，请在列表里手动绑定')
          }
        }
        message.success('技能已创建')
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

  const remove = (row: SkillRow) => {
    modal.confirm({
      title: `删除技能「${row.display_name || row.name}」？`,
      content: `删除后不可恢复（skill_id: ${row.skill_id}）。若已被场景引用，请先调整场景绑定。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        if (!tenantId) return
        try {
          await skillsApi.remove(tenantId, row.skill_id)
          message.success('已删除')
          if (editing?.skill_id === row.skill_id) {
            setOpen(false)
            setEditing(null)
          }
          await load()
        } catch (e) {
          // 409 = 被场景/技能引用，后端给的是可直接展示的中文原因
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  // ===== 版本历史抽屉 =====
  const [versionSkill, setVersionSkill] = useState<SkillRow | null>(null)
  const [versions, setVersions] = useState<SkillVersion[]>([])
  const [versionsLoading, setVersionsLoading] = useState(false)
  const [rollingBack, setRollingBack] = useState(0)

  const loadVersions = useCallback(
    async (skillId: string) => {
      if (!tenantId) return
      setVersionsLoading(true)
      try {
        const res = await skillsApi.versions(tenantId, skillId)
        setVersions(res.items || [])
      } catch (e) {
        setVersions([])
        message.error((e as Error).message || '加载版本历史失败')
      } finally {
        setVersionsLoading(false)
      }
    },
    [tenantId, message],
  )

  const openVersions = (row: SkillRow) => {
    setVersionSkill(row)
    setVersions([])
    void loadVersions(row.skill_id)
  }

  const rollback = (versionNo: number) => {
    if (!tenantId || !versionSkill) return
    modal.confirm({
      title: `回滚到 v${versionNo}？`,
      content: '会用该版本内容覆盖当前技能（保留启用/停用状态），并生成一个新版本记录。',
      okText: '回滚',
      cancelText: '取消',
      onOk: async () => {
        setRollingBack(versionNo)
        try {
          const saved = await skillsApi.rollback(tenantId, versionSkill.skill_id, versionNo)
          message.success(`已回滚，当前版本 v${saved.version}`)
          await Promise.all([loadVersions(versionSkill.skill_id), load()])
        } catch (e) {
          message.error((e as Error).message || '回滚失败')
        } finally {
          setRollingBack(0)
        }
      },
    })
  }

  const copySkill = async (row: SkillRow) => {
    if (!tenantId) return
    try {
      const copied = await skillsApi.copy(tenantId, row.skill_id)
      message.success(`已复制为租户级技能「${copied.display_name || copied.name}」（默认停用）`)
      await load()
    } catch (e) {
      message.error((e as Error).message || '复制失败')
    }
  }

  const columns: ColumnsType<SkillRow> = [
    {
      title: '技能',
      dataIndex: 'display_name',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>
            {row.display_name || row.name}
            {!row.tenant_id && (
              <Tag color="geekblue" style={{ marginLeft: 6 }}>
                平台级
              </Tag>
            )}
            {row.origin === 'ai' && (
              <Tag color="cyan" style={{ marginLeft: 6 }}>
                AI 生成
              </Tag>
            )}
          </div>
          <div className="muted">{row.description || '—'}</div>
        </div>
      ),
    },
    {
      title: '技能 ID',
      dataIndex: 'skill_id',
      width: 160,
      render: (_: unknown, row) => <span className="mono">{row.skill_id}</span>,
    },
    {
      title: '分类',
      dataIndex: 'category',
      width: 110,
      render: (_: unknown, row) => <Tag color="purple">{labelOf(CATEGORY_OPTIONS, row.category)}</Tag>,
    },
    {
      title: '触发词',
      dataIndex: 'trigger_words',
      width: 200,
      render: (_: unknown, row) => {
        const words = row.trigger_words || []
        if (!words.length) return <span className="muted">—</span>
        return (
          <Space size={4} wrap>
            {words.slice(0, 3).map((w) => (
              <Tag key={w}>{w}</Tag>
            ))}
            {words.length > 3 && <span className="muted">+{words.length - 3}</span>}
          </Space>
        )
      },
    },
    {
      title: '置信阈值',
      dataIndex: 'confidence_threshold',
      width: 100,
      render: (_: unknown, row) => `${Math.round((row.confidence_threshold ?? 0.7) * 100)}%`,
    },
    {
      title: '优先级',
      dataIndex: 'priority',
      width: 80,
      render: (_: unknown, row) => row.priority ?? 50,
    },
    {
      title: '版本',
      dataIndex: 'version',
      width: 80,
      render: (_: unknown, row) => <Tag>v{row.version ?? 1}</Tag>,
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 90,
      render: (_: unknown, row) =>
        row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>,
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.updated_at)}</span>,
    },
    {
      title: '操作',
      width: scenarioId ? 300 : 230,
      render: (_: unknown, row) => {
        const platform = !row.tenant_id
        return (
          <Space size={0} wrap>
            {scenarioId && !platform && (
              <Button
                type="link"
                size="small"
                icon={<LinkOutlined />}
                loading={bindingId === row.skill_id}
                onClick={() => void toggleBind(row)}
              >
                {boundIds.includes(row.skill_id) ? '解绑' : '绑定'}
              </Button>
            )}
            <Button type="link" size="small" icon={<HistoryOutlined />} onClick={() => openVersions(row)}>
              历史
            </Button>
            <Button type="link" size="small" icon={<CopyOutlined />} onClick={() => void copySkill(row)}>
              复制
            </Button>
            {!platform && (
              <>
                <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
                  编辑
                </Button>
                <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
                  删除
                </Button>
              </>
            )}
          </Space>
        )
      },
    },
  ]

  return (
    <Card size="small" bordered={false}>
      {scenarioId && (
        <Alert
          type="info"
          showIcon
          style={{ marginBottom: 12 }}
          message={
            <span>
              当前场景：<b>{scenarioName}</b>
              <Link to="/scenes" style={{ marginLeft: 12 }}>
                <ArrowLeftOutlined /> 返回场景管理
              </Link>
            </span>
          }
          description="话术技能随场景走：在这里绑定的技能会写入该场景的 skills 列表（最多 5 个）。默认技能/兜底技能请在场景编辑页设置。"
        />
      )}
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索当前页（名称 / 描述 / ID / 触发词）"
          style={{ width: 240 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          style={{ width: 150 }}
          placeholder="全部分类"
          value={category}
          onChange={(v: string | undefined) => setCategory(v)}
          options={CATEGORY_OPTIONS}
        />
        <Select
          allowClear
          style={{ width: 110 }}
          placeholder="状态"
          value={statusFilter}
          onChange={(v: 'enabled' | 'disabled' | undefined) => setStatusFilter(v)}
          options={[
            { value: 'enabled', label: '启用' },
            { value: 'disabled', label: '停用' },
          ]}
        />
        {scenarioId && (
          <Checkbox checked={onlyBound} onChange={(e) => setOnlyBound(e.target.checked)}>
            只看已绑定（{boundIds.length}）
          </Checkbox>
        )}
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button
          type="primary"
          icon={<PlusOutlined />}
          disabled={!base || (!!scenarioId && boundIds.length >= 5)}
          onClick={openCreate}
        >
          新建技能
        </Button>
        <Button icon={<ImportOutlined />} disabled={!base} loading={importingSample} onClick={() => void applySample()}>
          导入样例
        </Button>
        <span className="muted">数据来自 PG（技能/绑定同源），保存后 ≤30s 内对通话生效。</span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<SkillRow>
        size="small"
        rowKey="skill_id"
        loading={loading}
        columns={columns}
        dataSource={filtered.slice((page - 1) * pageSize, (page - 1) * pageSize + pageSize)}
        locale={{
          emptyText: <Empty description={search || category ? '当前页没有匹配的技能' : '暂无技能，点击「新建技能」创建'} />,
        }}
        pagination={{
          current: page,
          pageSize,
          total: filtered.length,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 条技能`,
          onChange: (p, ps) => {
            setPage(ps === pageSize ? p : 1)
            setPageSize(ps)
          },
        }}
      />

      <Drawer
        open={open}
        width={720}
        forceRender
        title={editing ? `编辑技能 · ${editing.display_name || editing.name}` : '新建技能'}
        onClose={() => setOpen(false)}
        extra={
          <Space>
            <Button onClick={() => setOpen(false)}>取消</Button>
            <Button type="primary" icon={<SaveOutlined />} loading={saving} onClick={() => void submit()}>
              保存
            </Button>
          </Space>
        }
      >
        <Form form={form} layout="vertical" size="small">
          {!editing && (
            <Card size="small" style={{ marginBottom: 12, background: '#fafafa' }}>
              <Space direction="vertical" style={{ width: '100%' }} size={8}>
                <div>
                  <RobotOutlined /> <b>AI 生成技能草稿</b>
                  <span className="muted"> · 描述业务需求，AI 生成后填入下方表单，人工核对修改再保存</span>
                </div>
                <Input.TextArea
                  rows={3}
                  value={aiOutline}
                  onChange={(e) => setAiOutline(e.target.value)}
                  placeholder="例如：处理退换货、保修与投诉；7 天无理由退货，主机保修 1 年，退款 3 个工作日到账"
                />
                <Button
                  icon={<RobotOutlined />}
                  loading={aiLoading}
                  disabled={!aiOutline.trim()}
                  onClick={() => void generateSkillDraft()}
                >
                  AI 生成
                </Button>
              </Space>
            </Card>
          )}
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="display_name" label="技能名称" rules={[{ required: true, message: '请输入技能名称' }]}>
                <Input maxLength={128} placeholder="例如：退款售后" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item
                name="name"
                label="技能标识 (name)"
                rules={[{ required: true, message: '请输入技能标识' }]}
                extra="英文唯一标识"
              >
                <Input maxLength={128} placeholder="refund_skill" />
              </Form.Item>
            </Col>
          </Row>

          <Form.Item name="description" label="技能描述">
            <Input.TextArea rows={2} maxLength={512} placeholder="这个技能做什么" />
          </Form.Item>

          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="category" label="技能分类" rules={[{ required: true, message: '请选择分类' }]}>
                <Select options={CATEGORY_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="priority" label="优先级" extra="数值越大越优先被匹配">
                <InputNumber min={0} max={100} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
          </Row>

          <Divider orientation="left" plain>
            角色设定
          </Divider>

          <Form.Item
            name="system_prompt"
            label="System Prompt · AI 角色设定与行为指令"
            rules={[{ required: true, message: '请输入 System Prompt' }]}
            extra="用 Markdown 组织：角色 / 职责 / 风格 / 禁区；支持 {customer_name} 等模板变量"
          >
            <Input.TextArea rows={10} className="mono" placeholder={DEFAULT_PROMPT} />
          </Form.Item>

          <Divider orientation="left" plain>
            触发词库
          </Divider>

          <Form.Item name="trigger_words" label="关键词触发" extra="输入后回车添加；客户说到任一关键词即激活此技能（OR 匹配）">
            <Select mode="tags" tokenSeparators={[',', '，']} placeholder="添加触发词" notFoundContent={null} />
          </Form.Item>

          <Form.Item name="trigger_pattern" label="正则触发 (trigger_pattern)" extra="高级模式：PREG 正则，匹配客户原始转写文本">
            <Input className="mono" placeholder="例如：我.{0,3}退.{0,3}款|我.{0,3}要.{0,3}投诉" />
          </Form.Item>

          <Divider orientation="left" plain>
            对话控制
          </Divider>

          <Form.Item name="confidence_threshold" label="置信度阈值" extra="AI 意图识别置信度低于此值时不切换到此技能">
            <Slider min={0} max={1} step={0.05} tooltip={{ formatter: (v) => `${Math.round((v ?? 0) * 100)}%` }} />
          </Form.Item>

          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="transfer_to_skill_id" label="溢出转技能" extra="本技能连续多轮无法回答时溢出到该技能">
                <Select allowClear showSearch optionFilterProp="label" placeholder="不溢出" options={otherSkillOptions} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="transfer_to" label="溢出转人工" extra="触发溢出时的最终去向">
                <Select allowClear placeholder="不转人工" options={TRANSFER_OPTIONS} />
              </Form.Item>
            </Col>
          </Row>

          <Form.Item name="max_duration_sec" label="最大持续时长（秒）" extra="技能最长执行时间，超时自动转入下一节点">
            <InputNumber min={10} max={1800} style={{ width: '100%' }} />
          </Form.Item>

          <Divider orientation="left" plain>
            高级参数
          </Divider>

          <Form.Item name="overflow_check_llm" label="AI 溢出检测" valuePropName="checked" extra="开启后由 AI 判断当前对话是否应离开此技能">
            <Switch checkedChildren="开" unCheckedChildren="关" />
          </Form.Item>

          <Form.Item name="enabled" label="启用此技能" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>

          <Form.Item name="version" label="版本号" extra="保存时自动 +1">
            <InputNumber min={1} style={{ width: '100%' }} disabled />
          </Form.Item>
        </Form>
      </Drawer>

      {/* 版本历史（skill_versions 快照，可回滚） */}
      <Drawer
        open={!!versionSkill}
        width={720}
        title={versionSkill ? `版本历史 · ${versionSkill.display_name || versionSkill.name}` : '版本历史'}
        onClose={() => setVersionSkill(null)}
        extra={
          <Space>
            <Button icon={<ReloadOutlined />} loading={versionsLoading} onClick={() => versionSkill && void loadVersions(versionSkill.skill_id)}>
              刷新
            </Button>
            {versionSkill && (
              <Button icon={<CopyOutlined />} onClick={() => void copySkill(versionSkill)}>
                复制为租户级
              </Button>
            )}
          </Space>
        }
      >
        <Alert
          type="info"
          showIcon
          style={{ marginBottom: 12 }}
          message="每次保存/回滚都会写入一条快照。回滚只覆盖业务字段，不会改变启用/停用状态。"
        />
        <Table<SkillVersion>
          size="small"
          rowKey="version_id"
          loading={versionsLoading}
          dataSource={versions}
          pagination={{ pageSize: 10, showSizeChanger: false }}
          columns={[
            {
              title: '版本',
              dataIndex: 'version_no',
              width: 80,
              render: (_: unknown, r) => <Tag>v{r.version_no}</Tag>,
            },
            {
              title: '类型',
              dataIndex: 'change_type',
              width: 90,
              render: (_: unknown, r) =>
                r.change_type === 'rollback' ? <Tag color="orange">回滚</Tag> : <Tag color="blue">保存</Tag>,
            },
            {
              title: '说明',
              dataIndex: 'change_log',
              render: (_: unknown, r) => <span className="muted">{r.change_log || '—'}</span>,
            },
            {
              title: '时间',
              dataIndex: 'created_at',
              width: 170,
              render: (_: unknown, r) => <span className="muted">{fmtTime(r.created_at)}</span>,
            },
            {
              title: '操作',
              width: 110,
              render: (_: unknown, r) =>
                versionSkill && r.version_no === (versionSkill.version ?? 0) ? (
                  <Tag color="green">当前</Tag>
                ) : (
                  <Button
                    type="link"
                    size="small"
                    loading={rollingBack === r.version_no}
                    onClick={() => rollback(r.version_no)}
                  >
                    回滚
                  </Button>
                ),
            },
          ]}
          locale={{ emptyText: <Empty description="暂无版本记录（旧数据可能只有 v1）" /> }}
        />
      </Drawer>
    </Card>
  )
}
