import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Col,
  Descriptions,
  Drawer,
  Empty,
  Form,
  Input,
  InputNumber,
  Row,
  Select,
  Space,
  Switch,
  Table,
  Tabs,
  Tag,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  DeleteOutlined,
  EditOutlined,
  PlusOutlined,
  ReloadOutlined,
  SaveOutlined,
  SearchOutlined,
  ApartmentOutlined,
  BookOutlined,
  ThunderboltOutlined,
} from '@ant-design/icons'
import { Link } from 'react-router-dom'
import { api, dbBase, qs } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 场景行（后端 scenarios 表：主键 scenario_id，租户级） */
interface ScenarioRow {
  scenario_id: string
  tenant_id?: string | null
  name: string
  display_name?: string | null
  description?: string | null
  kind?: string | null
  mode?: string | null
  version?: number | null
  greeting?: string | null
  /** JSONB 数组：意图分支技能 id 列表 */
  skills?: unknown
  default_skill_id?: string | null
  fallback_skill_id?: string | null
  knowledge_base_id?: string | null
  /** JSONB 对象：安全策略 */
  safety_config?: Record<string, unknown> | null
  silence_timeout_sec?: number | null
  max_turns?: number | null
  end_skill_id?: string | null
  /** 业务大类（教育/金融/医疗...） */
  biz_category?: string | null
  /** 业务细分（小学二年级/初中三年级...） */
  biz_grade?: string | null
  /** 绑定的流程图模板 ID（FlowEditor 自动创建后回填） */
  flow_template_id?: number | null
  enabled?: boolean | null
  created_at?: string | null
  updated_at?: string | null
}

interface SkillRow {
  skill_id: string
  name: string
  display_name?: string | null
}

interface BizTypeRow {
  biz_id: string
  name: string
  parent_id?: string | null
  sort_order?: number | null
  enabled?: boolean | null
}

interface KbRow {
  kb_id: string
  name: string
}

/** 设计器表单（与旧 crud-ui 场景设计器字段一致） */
interface ScenarioForm {
  name: string
  display_name?: string
  description?: string
  kind: string
  mode: string
  biz_category?: string
  biz_grade?: string
  knowledge_base_id?: string
  greeting?: string
  enabled: boolean
  default_skill_id?: string
  fallback_skill_id?: string
  end_skill_id?: string
  skill_branches?: string[]
  silence_timeout_sec: number
  max_turns: number
  safety_config_text?: string
  version: number
}

interface Option {
  value: string
  label: string
}

const KIND_OPTIONS: Option[] = [
  { value: 'customer_service', label: '智能客服' },
  { value: 'telemarketing', label: '智能外呼' },
  { value: 'collection', label: '催收提醒' },
  { value: 'survey', label: '满意度调查' },
  { value: 'welcome', label: '来电欢迎' },
]

const MODE_OPTIONS: Option[] = [
  { value: 'inbound', label: '被叫（客户呼入）' },
  { value: 'outbound', label: '主叫（AI 外呼）' },
  { value: 'two_way', label: '双向' },
]

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

/** scenarios.skills 是 JSONB 数组，历史数据可能是字符串数组或对象数组 */
function parseSkillBranches(raw: unknown): string[] {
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

export default function Scenes() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<ScenarioForm>()

  const base = tenantId ? dbBase(tenantId) : ''

  const [rows, setRows] = useState<ScenarioRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [kindFilter, setKindFilter] = useState<string | undefined>(undefined)
  const [bizFilter, setBizFilter] = useState<string | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<ScenarioRow | null>(null)
  const [activeTab, setActiveTab] = useState('basic')
  const [saving, setSaving] = useState(false)

  const [skillOptions, setSkillOptions] = useState<Option[]>([])
  const [bizTypeRows, setBizTypeRows] = useState<BizTypeRow[]>([])
  const [kbOptions, setKbOptions] = useState<Option[]>([])

  // ===== 列表：服务端分页 =====
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<ScenarioRow>>(
        `${base}/scenarios${qs({ page, page_size: pageSize, order_by: 'created_at DESC' })}`,
      )
      setRows(res.items || [])
      setTotal(res.total || 0)
    } catch (e) {
      setRows([])
      setTotal(0)
      setErr((e as Error).message || '加载场景列表失败')
    } finally {
      setLoading(false)
    }
  }, [base, page, pageSize])

  useEffect(() => {
    void load()
  }, [load])

  // ===== 下拉引用数据：技能 / 业务类型字典 / 知识库 =====
  const loadRefs = useCallback(async () => {
    if (!base) return
    const [skills, bizTypes, kbs] = await Promise.all([
      api.get<PageResult<SkillRow>>(`${base}/skills${qs({ page: 1, page_size: 200 })}`).catch(() => null),
      api
        .get<PageResult<BizTypeRow>>(`${base}/biz-types${qs({ page: 1, page_size: 200, order_by: 'sort_order ASC' })}`)
        .catch(() => null),
      api.get<PageResult<KbRow>>(`${base}/knowledge-bases${qs({ page: 1, page_size: 200 })}`).catch(() => null),
    ])
    setSkillOptions(
      (skills?.items || []).map((s) => ({ value: s.skill_id, label: s.display_name || s.name || s.skill_id })),
    )
    setBizTypeRows((bizTypes?.items || []).filter((b) => b.enabled !== false))
    setKbOptions((kbs?.items || []).map((k) => ({ value: k.kb_id, label: k.name || k.kb_id })))
  }, [base])

  useEffect(() => {
    void loadRefs()
  }, [loadRefs])

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (kindFilter && r.kind !== kindFilter) return false
      if (bizFilter && r.biz_category !== bizFilter) return false
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (!q) return true
      return `${r.display_name || ''} ${r.name || ''} ${r.description || ''} ${r.scenario_id} ${r.biz_category || ''} ${r.biz_grade || ''}`
        .toLowerCase()
        .includes(q)
    })
  }, [rows, search, kindFilter, bizFilter, statusFilter])

  /** 业务大类（字典 level=1）/ 业务细分（level=2，按所选大类过滤） */
  const bizCategories = useMemo(
    () => bizTypeRows.filter((b) => !b.parent_id).sort((a, b) => (a.sort_order || 0) - (b.sort_order || 0)),
    [bizTypeRows],
  )

  const bizCategoryOptions: Option[] = useMemo(
    () => bizCategories.map((b) => ({ value: b.name, label: b.name })),
    [bizCategories],
  )

  const bizCategory = Form.useWatch('biz_category', form) as string | undefined

  const bizGradeOptions: Option[] = useMemo(() => {
    if (!bizCategory) return []
    const parent = bizCategories.find((b) => b.name === bizCategory)
    if (!parent) return []
    return bizTypeRows
      .filter((b) => b.parent_id && b.parent_id === parent.biz_id)
      .sort((a, b) => (a.sort_order || 0) - (b.sort_order || 0))
      .map((b) => ({ value: b.name, label: b.name }))
  }, [bizCategory, bizCategories, bizTypeRows])

  // ===== 打开设计器 =====
  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: `scene_${Date.now().toString(36)}`,
      display_name: '新建对话场景',
      description: '',
      kind: 'customer_service',
      mode: 'outbound',
      greeting: '您好，这里是智能客服，请问有什么可以帮您？',
      enabled: true,
      skill_branches: [],
      silence_timeout_sec: 30,
      max_turns: 30,
      safety_config_text: '',
      version: 1,
    })
    setActiveTab('basic')
    setOpen(true)
  }

  const openEdit = (row: ScenarioRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name || '',
      display_name: row.display_name || '',
      description: row.description || '',
      kind: row.kind || 'customer_service',
      mode: row.mode || 'outbound',
      knowledge_base_id: row.knowledge_base_id || undefined,
      biz_category: row.biz_category || undefined,
      biz_grade: row.biz_grade || undefined,
      greeting: row.greeting || '',
      enabled: row.enabled !== false,
      default_skill_id: row.default_skill_id || undefined,
      fallback_skill_id: row.fallback_skill_id || undefined,
      end_skill_id: row.end_skill_id || undefined,
      skill_branches: parseSkillBranches(row.skills),
      silence_timeout_sec: row.silence_timeout_sec ?? 30,
      max_turns: row.max_turns ?? 30,
      safety_config_text:
        row.safety_config && Object.keys(row.safety_config).length ? JSON.stringify(row.safety_config, null, 2) : '',
      version: row.version ?? 1,
    })
    setActiveTab('basic')
    setOpen(true)
  }

  // ===== 保存：新建走 POST /db/scenarios，编辑走 PUT /db/scenarios/{id} =====
  const submit = async () => {
    if (!base) return
    let values: ScenarioForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    let safety: Record<string, unknown> = {}
    const raw = (values.safety_config_text || '').trim()
    if (raw) {
      try {
        const parsed: unknown = JSON.parse(raw)
        if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) throw new Error('必须是 JSON 对象')
        safety = parsed as Record<string, unknown>
      } catch (e) {
        setActiveTab('advanced')
        message.error(`安全配置 JSON 不合法：${(e as Error).message}`)
        return
      }
    }

    const payload = (id: string, version: number) => ({
      scenario_id: id,
      name: (values.name || '').trim(),
      display_name: (values.display_name || '').trim() || (values.name || '').trim(),
      description: values.description || '',
      kind: values.kind,
      mode: values.mode,
      version,
      greeting: values.greeting || '',
      skills: values.skill_branches || [],
      default_skill_id: values.default_skill_id || null,
      fallback_skill_id: values.fallback_skill_id || null,
      knowledge_base_id: values.knowledge_base_id || null,
      biz_category: values.biz_category || null,
      biz_grade: values.biz_grade || null,
      safety_config: safety,
      silence_timeout_sec: values.silence_timeout_sec ?? 30,
      max_turns: values.max_turns ?? 30,
      end_skill_id: values.end_skill_id || null,
      enabled: !!values.enabled,
    })

    setSaving(true)
    try {
      if (editing) {
        const nextVersion = (editing.version ?? 1) + 1
        await api.put(`${base}/scenarios/${encodeURIComponent(editing.scenario_id)}`, payload(editing.scenario_id, nextVersion))
        message.success(`场景已保存（v${nextVersion}）`)
      } else {
        const id = `scene-${Date.now().toString(36)}`
        await api.post(`${base}/scenarios`, payload(id, 1))
        message.success('场景已创建')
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

  const remove = (row: ScenarioRow) => {
    modal.confirm({
      title: `删除场景「${row.display_name || row.name}」？`,
      content: `删除后不可恢复（scenario_id: ${row.scenario_id}）。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/scenarios/${encodeURIComponent(row.scenario_id)}`)
          message.success('已删除')
          if (editing?.scenario_id === row.scenario_id) {
            setOpen(false)
            setEditing(null)
          }
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const columns: ColumnsType<ScenarioRow> = [
    {
      title: '场景',
      dataIndex: 'display_name',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.display_name || row.name}</div>
          <div className="muted">{row.description || '—'}</div>
        </div>
      ),
    },
    {
      title: '场景 ID',
      dataIndex: 'scenario_id',
      width: 170,
      render: (_: unknown, row) => <span className="mono">{row.scenario_id}</span>,
    },
    {
      title: '业务类型',
      dataIndex: 'kind',
      width: 110,
      render: (_: unknown, row) => <Tag color="blue">{labelOf(KIND_OPTIONS, row.kind)}</Tag>,
    },
    {
      title: '业务分类',
      key: 'biz',
      width: 140,
      render: (_: unknown, row) => (
        <span>
          {row.biz_category ? <Tag color="geekblue">{row.biz_category}</Tag> : null}
          {row.biz_grade ? <Tag color="purple">{row.biz_grade}</Tag> : null}
          {!row.biz_category && !row.biz_grade ? <span className="muted">未分类</span> : null}
        </span>
      ),
    },
    {
      title: '通话模式',
      dataIndex: 'mode',
      width: 130,
      render: (_: unknown, row) => <Tag>{labelOf(MODE_OPTIONS, row.mode)}</Tag>,
    },
    {
      title: '技能 / 知识库',
      key: 'binds',
      width: 170,
      render: (_: unknown, row) => {
        const bound = parseSkillBranches(row.skills)
        const kbName = row.knowledge_base_id
          ? kbOptions.find((o) => o.value === row.knowledge_base_id)?.label || row.knowledge_base_id
          : ''
        return (
          <Space size={4} wrap>
            <Tag color={bound.length ? 'orange' : 'default'}>技能 {bound.length}</Tag>
            {kbName ? <Tag color="cyan">{kbName}</Tag> : <Tag>无知识库</Tag>}
          </Space>
        )
      },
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
      width: 330,
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Link to={`/skills?scenario=${row.scenario_id}`}>
            <Button type="link" size="small" icon={<ThunderboltOutlined />}>
              技能
            </Button>
          </Link>
          <Link to={`/knowledge?scenario=${row.scenario_id}`}>
            <Button type="link" size="small" icon={<BookOutlined />}>
              知识库
            </Button>
          </Link>
          <Link to={`/flow-editor?scenario=${row.scenario_id}`}>
            <Button type="link" size="small" icon={<ApartmentOutlined />}>
              编排
            </Button>
          </Link>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const skillSelect = (placeholder: string) => (
    <Select
      allowClear
      showSearch
      optionFilterProp="label"
      placeholder={placeholder}
      options={skillOptions}
    />
  )

  return (
    <Card size="small" bordered={false}>
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索当前页（名称 / 描述 / ID / 业务分类）"
          style={{ width: 260 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="业务类型"
          style={{ width: 140 }}
          value={kindFilter}
          onChange={(v: string | undefined) => setKindFilter(v)}
          options={KIND_OPTIONS}
        />
        <Select
          allowClear
          placeholder="业务大类"
          style={{ width: 140 }}
          value={bizFilter}
          onChange={(v: string | undefined) => setBizFilter(v)}
          options={bizCategoryOptions}
        />
        <Select
          allowClear
          placeholder="状态"
          style={{ width: 110 }}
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
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={openCreate}>
          新建场景
        </Button>
        <span className="muted">分页由服务端返回；后端未提供搜索参数，搜索只过滤当前页。</span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<ScenarioRow>
        size="small"
        rowKey="scenario_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        locale={{
          emptyText: <Empty description={search ? '当前页没有匹配的场景' : '暂无场景，点击「新建场景」创建'} />,
        }}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 个场景`,
          onChange: (p, ps) => {
            setPage(ps === pageSize ? p : 1)
            setPageSize(ps)
          },
        }}
      />

      <Drawer
        open={open}
        width="100%"
        forceRender
        title={editing ? `编辑场景 · ${editing.display_name || editing.name}` : '新建场景'}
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
        <div style={{ maxWidth: 960, margin: '0 auto' }}>
        <Form form={form} layout="vertical" size="small">
          <Tabs
            activeKey={activeTab}
            onChange={setActiveTab}
            items={[
              {
                key: 'basic',
                label: '基本设置',
                forceRender: true,
                children: (
                  <>
                    <Row gutter={12}>
                      <Col span={12}>
                        <Form.Item
                          name="display_name"
                          label="场景名称"
                          rules={[{ required: true, message: '请输入场景名称' }]}
                        >
                          <Input maxLength={128} placeholder="例如：售前咨询" />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item
                          name="name"
                          label="场景标识 (name)"
                          rules={[{ required: true, message: '请输入场景标识' }]}
                          extra="英文唯一标识，用于接口与日志检索"
                        >
                          <Input maxLength={128} placeholder="presale_inbound" />
                        </Form.Item>
                      </Col>
                    </Row>

                    <Form.Item name="description" label="场景描述">
                      <Input.TextArea rows={2} maxLength={512} placeholder="这个场景解决什么业务问题" />
                    </Form.Item>

                    <Row gutter={12}>
                      <Col span={12}>
                        <Form.Item name="kind" label="业务类型" rules={[{ required: true, message: '请选择业务类型' }]}>
                          <Select options={KIND_OPTIONS} />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item name="mode" label="通话模式" rules={[{ required: true, message: '请选择通话模式' }]}>
                          <Select options={MODE_OPTIONS} />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item
                          name="biz_category"
                          label="业务大类"
                          extra="下拉取值来自「业务类型管理」，如：教育 / 金融 / 医疗"
                        >
                          <Select
                            allowClear
                            showSearch
                            optionFilterProp="label"
                            placeholder="选择业务大类"
                            options={bizCategoryOptions}
                            notFoundContent="暂无业务大类，请先到「业务类型管理」创建"
                            onChange={() => form.setFieldValue('biz_grade', undefined)}
                          />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item
                          name="biz_grade"
                          label="业务细分"
                          extra="按所选业务大类联动，如：小学二年级 / 初中三年级"
                        >
                          <Select
                            allowClear
                            showSearch
                            optionFilterProp="label"
                            placeholder={bizCategory ? '选择业务细分' : '请先选择业务大类'}
                            options={bizGradeOptions}
                            disabled={!bizCategory}
                            notFoundContent={
                              bizCategory ? '该大类下暂无细分，请到「业务类型管理」添加' : '请先选择业务大类'
                            }
                          />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item name="knowledge_base_id" label="关联知识库" extra="回答依据来源（RAG 检索增强）">
                          <Select
                            allowClear
                            showSearch
                            optionFilterProp="label"
                            placeholder="无（纯对话）"
                            options={kbOptions}
                          />
                        </Form.Item>
                      </Col>
                    </Row>

                    {/* 技能绑定：紧跟基本设置，方便几百个话术各自配技能 */}
                    <Row gutter={12}>
                      <Col span={12}>
                        <Form.Item name="default_skill_id" label="默认技能" extra="新对话默认激活的技能，可被意图识别覆盖">
                          {skillSelect('由 AI 自主决策')}
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item name="fallback_skill_id" label="兜底技能" extra="AI 无法回答或触发安全事件时使用">
                          {skillSelect('默认安全兜底')}
                        </Form.Item>
                      </Col>
                    </Row>
                    <Form.Item
                      name="skill_branches"
                      label="意图分支技能"
                      extra="识别到对应意图时切换到该技能处理（最多 5 个）"
                      rules={[{ max: 5, message: '最多绑定 5 个分支技能' }]}
                    >
                      <Select
                        mode="multiple"
                        allowClear
                        optionFilterProp="label"
                        placeholder="选择分支技能（最多 5 个）"
                        options={skillOptions}
                        maxTagCount={5}
                      />
                    </Form.Item>

                    <Form.Item
                      name="greeting"
                      label="开场问候"
                      extra="客户接通后 AI 说的第一句话，支持变量 {customer_name} / {date} / {time}"
                    >
                      <Input.TextArea rows={3} maxLength={1000} placeholder="您好，这里是智能客服，请问有什么可以帮您？" />
                    </Form.Item>

                    <Form.Item name="enabled" label="启用此场景" valuePropName="checked">
                      <Switch checkedChildren="启用" unCheckedChildren="停用" />
                    </Form.Item>

                    {/* 编排入口：仅编辑已有场景时显示 */}
                    {editing && (
                      <Alert
                        type="info"
                        showIcon
                        style={{ marginTop: 8 }}
                        message="节点级流程图编排"
                        description={
                          <Space direction="vertical" size={4} style={{ marginTop: 4 }}>
                            <span>开场白 → 每个节点说什么、客户说什么后跳到哪个节点，在拖拽画布完成。</span>
                            <Link to={`/flow-editor?scenario=${editing.scenario_id}`}>
                              <Button type="primary" ghost icon={<ApartmentOutlined />} size="small">
                                打开流程图编排（{editing.flow_template_id ? '已绑定模板 #' + editing.flow_template_id : '自动创建'}）
                              </Button>
                            </Link>
                          </Space>
                        }
                      />
                    )}

                    <Alert
                      type="warning"
                      showIcon
                      style={{ marginTop: 8 }}
                      message="安全约束"
                      description="敏感词拦截 / 涉政辱骂检测 / 转人工触发的详细规则配置在「质量监控」（boundary_events 表），此处仅做场景级引用。"
                    />
                  </>
                ),
              },
              {
                key: 'advanced',
                label: '高级参数',
                forceRender: true,
                children: (
                  <>
                    <Row gutter={12}>
                      <Col span={12}>
                        <Form.Item
                          name="silence_timeout_sec"
                          label="静音超时（秒）"
                          extra="客户连续 N 秒未说话时触发兜底或挂机"
                        >
                          <InputNumber min={5} max={300} style={{ width: '100%' }} />
                        </Form.Item>
                      </Col>
                      <Col span={12}>
                        <Form.Item name="max_turns" label="最大对话轮次" extra="单通对话最多轮次，超出自动结束">
                          <InputNumber min={1} max={200} style={{ width: '100%' }} />
                        </Form.Item>
                      </Col>
                    </Row>

                    <Form.Item name="end_skill_id" label="结束技能" extra="对话正常结束时使用的话术">
                      {skillSelect('默认结束语')}
                    </Form.Item>

                    <Form.Item
                      name="safety_config_text"
                      label="安全配置 (safety_config)"
                      extra='留空使用系统默认策略，例如 {"block_profanity": true, "transfer_hotwords": ["转人工"]}'
                    >
                      <Input.TextArea rows={6} className="mono" placeholder='{"block_profanity": true}' />
                    </Form.Item>

                    <Form.Item name="version" label="版本号" extra="保存时自动 +1，用于版本追踪">
                      <InputNumber min={1} style={{ width: '100%' }} disabled />
                    </Form.Item>
                  </>
                ),
              },
              {
                key: 'versions',
                label: '版本历史',
                forceRender: true,
                children: (
                  <>
                    <Alert
                      type="info"
                      showIcon
                      style={{ marginBottom: 12 }}
                      message="版本历史为只读占位"
                      description="保存场景时版本号 +1，快照由后端写入 scenario_versions 表；该表未开放租户级接口，本页只展示当前版本与时间戳。"
                    />
                    <Descriptions size="small" column={1} bordered>
                      <Descriptions.Item label="场景 ID">{editing?.scenario_id || '保存后生成'}</Descriptions.Item>
                      <Descriptions.Item label="当前版本">v{editing?.version ?? 1}</Descriptions.Item>
                      <Descriptions.Item label="创建时间">{fmtTime(editing?.created_at)}</Descriptions.Item>
                      <Descriptions.Item label="更新时间">{fmtTime(editing?.updated_at)}</Descriptions.Item>
                    </Descriptions>
                  </>
                ),
              },
            ]}
          />
        </Form>
        </div>
      </Drawer>
    </Card>
  )
}
