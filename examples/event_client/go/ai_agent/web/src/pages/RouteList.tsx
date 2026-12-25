import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Descriptions,
  Form,
  Input,
  InputNumber,
  Modal,
  Select,
  Space,
  Switch,
  Table,
  Tag,
  Tooltip,
  Typography,
} from 'antd'
import type { TableColumnsType } from 'antd'
import {
  DeleteOutlined,
  EditOutlined,
  PlusOutlined,
  ReloadOutlined,
  SearchOutlined,
  SyncOutlined,
  ThunderboltOutlined,
} from '@ant-design/icons'
import { api, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 呼入路由规则（表 route_rules） */
interface RouteRule {
  route_id: number
  tenant_id: string
  match_re: string
  detail_name: string
  route_name: string
  template_id: number
  backend_name: string
  /** internal(5060 分机/内网) / external(5080 外线)：dialplan 按 profile 分区 */
  profile_name: string
  priority: number
  enabled: boolean
  nsbc_tenant_id: number
  nsbc_rule_id?: number | null
  sync_status: string
  last_error: string
  created_at?: string
  updated_at?: string
}

/** 话术模板（GET /flow/templates） */
interface FlowTemplate {
  template_id: number
  name: string
  version: number
  node_count?: number
  scenario_name?: string
  scenario_id?: string
}

/** 保存/重同步返回 */
interface SaveResp {
  rule?: RouteRule
  sync_status?: string
  sync_error?: string
}

/** POST /route/test 返回 */
interface RegexTestResp {
  valid: boolean
  matched: boolean
  error?: string
}

interface RuleFormValues {
  detail_name: string
  match_re: string
  route_name?: string
  template_id: number
  backend_name: string
  /** internal(5060 分机/内网) / external(5080 外线)：dialplan 按 profile 分区 */
  profile_name: string
  priority: number
  nsbc_tenant_id: number
  enabled: boolean
}

/** 规则测试单行结果 */
interface TestRow {
  route_id: number
  name: string
  match_re: string
  priority: number
  target: string
  app_chain: string
  matched: boolean
  reason: string
}

const BACKEND_RE = /^[A-Za-z0-9_-]{1,64}$/

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

/** 目标：local:ai:<backend> */
function targetOf(_backend: string): string {
  // 不再拼场景名：号码→场景由 agent 按 (profile, 被叫号) 匹配
  return 'local:ai'
}

/** app_chain：data 留空（agent 靠 profile+被叫号选场景） */
function appChainOf(_backend: string): string {
  return '[{"app":"ai","data":""}]'
}

/** 呼入路由：规则 CRUD + NSBC dialplan 同步 + 规则测试 */
export default function RouteList() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<RuleFormValues>()
  const backendWatch = Form.useWatch('backend_name', form)

  const [rules, setRules] = useState<RouteRule[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [listErr, setListErr] = useState('')

  const [templates, setTemplates] = useState<FlowTemplate[]>([])
  const [tplErr, setTplErr] = useState('')

  const [dialogOpen, setDialogOpen] = useState(false)
  const [editing, setEditing] = useState<RouteRule | null>(null)
  const [saving, setSaving] = useState(false)
  const [resyncingId, setResyncingId] = useState<number | null>(null)
  const [search, setSearch] = useState('')
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  const [testOpen, setTestOpen] = useState(false)
  const [testInput, setTestInput] = useState('1001')
  const [testing, setTesting] = useState(false)
  const [testRows, setTestRows] = useState<TestRow[]>([])
  const [testHit, setTestHit] = useState<TestRow | null>(null)
  const [testMsg, setTestMsg] = useState('')

  /** 规则列表（服务端分页） */
  const loadRules = useCallback(
    async (p: number, ps: number) => {
      if (!tenantId) return
      setLoading(true)
      setListErr('')
      try {
        const res = await api.get<PageResult<RouteRule>>(
          `${tenantBase(tenantId)}/route/rules${qs({ page: p, page_size: ps })}`,
        )
        const items = res.items || []
        setRules(items)
        setTotal(res.total || items.length)
      } catch (e) {
        setRules([])
        setTotal(0)
        setListErr(errText(e))
      } finally {
        setLoading(false)
      }
    },
    [tenantId],
  )

  /** 本地过滤：关键词 + 启停状态 */
  const filteredRules = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rules.filter((r) => {
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (!q) return true
      return `${r.match_re || ''} ${r.detail_name || ''} ${r.route_name || ''} ${r.backend_name || ''} ${r.template_id}`
        .toLowerCase()
        .includes(q)
    })
  }, [rules, search, statusFilter])

  /** 话术模板（下拉选项 + 列表展示模板名） */
  const loadTemplates = useCallback(async () => {
    if (!tenantId) return
    setTplErr('')
    try {
      const res = await api.get<PageResult<FlowTemplate>>(
        `${tenantBase(tenantId)}/flow/templates${qs({ page: 1, page_size: 200 })}`,
      )
      setTemplates(res.items || [])
    } catch (e) {
      setTemplates([])
      setTplErr(errText(e))
    }
  }, [tenantId])

  useEffect(() => {
    void loadRules(page, pageSize)
  }, [loadRules, page, pageSize])

  useEffect(() => {
    void loadTemplates()
  }, [loadTemplates])

  /** 话术模板列渲染：场景名/模板名加粗 + id/版本灰色小字，避免只看到一串数字 */
  const renderTemplate = (id: number) => {
    const t = templates.find((x) => x.template_id === id)
    if (!t) {
      return <span className="mono">#{id}</span>
    }
    const label = t.scenario_name ? `${t.scenario_name} · ${t.name}` : t.name
    return (
      <span>
        <Typography.Text strong>{label}</Typography.Text>
        <span className="muted"> · #{id} v{t.version}</span>
      </span>
    )
  }

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      detail_name: '',
      match_re: '',
      route_name: '',
      backend_name: '',   // 留空 → 后端自动用场景 ID
      profile_name: 'internal',
      priority: 10,
      nsbc_tenant_id: 1,
      enabled: true,
    })
    setDialogOpen(true)
  }

  const openEdit = (row: RouteRule) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      detail_name: row.detail_name,
      match_re: row.match_re,
      route_name: row.route_name,
      template_id: row.template_id,
      backend_name: row.backend_name || '',
      profile_name: row.profile_name || 'internal',
      priority: row.priority,
      nsbc_tenant_id: row.nsbc_tenant_id || 1,
      enabled: row.enabled,
    })
    setDialogOpen(true)
  }

  const onSave = async () => {
    if (!tenantId) return
    let values: RuleFormValues
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    setSaving(true)
    try {
      const body = {
        match_re: values.match_re.trim(),
        detail_name: (values.detail_name || '').trim(),
        route_name: (values.route_name || '').trim(),
        template_id: values.template_id,
        backend_name: (values.backend_name || '').trim(),
        profile_name: values.profile_name || 'internal',
        priority: values.priority,
        enabled: values.enabled,
        nsbc_tenant_id: values.nsbc_tenant_id || 1,
      }
      const res = editing
        ? await api.put<SaveResp>(`${tenantBase(tenantId)}/route/rules/${editing.route_id}`, body)
        : await api.post<SaveResp>(`${tenantBase(tenantId)}/route/rules`, body)
      setDialogOpen(false)
      await loadRules(page, pageSize)
      if (res.sync_status === 'failed') {
        message.warning(`已保存，但 NSBC 同步失败：${res.sync_error || '未知原因'}`)
      } else {
        message.success(editing ? '已保存并同步到 NSBC' : '已创建并同步到 NSBC')
      }
    } catch (e) {
      message.error(`保存失败：${errText(e)}`)
    } finally {
      setSaving(false)
    }
  }

  const onDelete = (row: RouteRule) => {
    modal.confirm({
      title: '删除路由规则',
      content: (
        <div>
          <div>
            确认删除规则 {row.match_re}？将先删除 NSBC dialplan 规则，再删除本地记录。
          </div>
          {row.nsbc_rule_id ? (
            <div className="muted">NSBC rule_id={row.nsbc_rule_id}</div>
          ) : (
            <div className="muted">该规则尚未同步到 NSBC</div>
          )}
        </div>
      ),
      okText: '删除',
      cancelText: '取消',
      okButtonProps: { danger: true },
      onOk: async () => {
        try {
          await api.del(`${tenantBase(tenantId)}/route/rules/${row.route_id}`)
          message.success('规则已删除')
          await loadRules(page, pageSize)
        } catch (e) {
          message.error(`删除失败（NSBC 侧处理未完成）：${errText(e)}`)
        }
      },
    })
  }

  const onResync = async (row: RouteRule) => {
    if (!tenantId) return
    setResyncingId(row.route_id)
    try {
      const res = await api.post<SaveResp>(`${tenantBase(tenantId)}/route/rules/${row.route_id}/resync`)
      await loadRules(page, pageSize)
      if (res.sync_status === 'failed') {
        message.warning(`重新同步失败：${res.sync_error || '未知原因'}`)
      } else {
        message.success('已重新同步到 NSBC')
      }
    } catch (e) {
      message.error(`重新同步失败：${errText(e)}`)
    } finally {
      setResyncingId(null)
    }
  }

  /** 规则测试：拉全量启用规则，按优先级依次调 /route/test，命中即停 */
  const runTest = async () => {
    if (!tenantId) return
    const input = testInput.trim()
    if (!input) {
      message.warning('请输入被叫号码')
      return
    }
    setTesting(true)
    setTestRows([])
    setTestHit(null)
    setTestMsg('')
    try {
      const res = await api.get<PageResult<RouteRule>>(
        `${tenantBase(tenantId)}/route/rules${qs({ page: 1, page_size: 200 })}`,
      )
      const candidates = (res.items || [])
        .filter((r) => r.enabled)
        .sort((a, b) => b.priority - a.priority || a.route_id - b.route_id)
      if (!candidates.length) {
        setTestMsg('当前没有启用中的路由规则，无法测试')
        return
      }
      const out: TestRow[] = []
      for (const r of candidates) {
        let matched = false
        let reason = '正则不匹配'
        try {
          const t = await api.post<RegexTestResp>(`${tenantBase(tenantId)}/route/test`, {
            pattern: r.match_re,
            input,
          })
          if (t.valid === false) {
            reason = `正则非法：${t.error || '未知错误'}`
          } else if (t.matched) {
            matched = true
            reason = '命中'
          }
        } catch (e) {
          reason = `测试失败：${errText(e)}`
        }
        out.push({
          route_id: r.route_id,
          name: r.detail_name || r.route_name || r.match_re,
          match_re: r.match_re,
          priority: r.priority,
          target: targetOf(r.backend_name),
          app_chain: appChainOf(r.backend_name),
          matched,
          reason,
        })
        if (matched) break
      }
      setTestRows(out)
      const hit = out.find((x) => x.matched) || null
      setTestHit(hit)
      setTestMsg(
        hit
          ? `命中规则：${hit.name}（优先级 ${hit.priority}），目标 ${hit.target}`
          : `未命中任何启用规则（已测试 ${out.length} 条，共 ${candidates.length} 条启用规则）`,
      )
    } catch (e) {
      setTestMsg(`规则测试失败：${errText(e)}`)
    } finally {
      setTesting(false)
    }
  }

  const syncInfo = (row: RouteRule): { color: string; label: string; tip: string } => {
    if (row.sync_status === 'failed') {
      return { color: 'red', label: '同步失败', tip: row.last_error || '同步失败，可点击「重同步」重试' }
    }
    if (row.sync_status === 'pending_delete') {
      return { color: 'gold', label: '待删除', tip: row.last_error || 'NSBC 侧删除失败' }
    }
    if (row.nsbc_rule_id) {
      return { color: 'green', label: '已同步', tip: `NSBC rule_id=${row.nsbc_rule_id}` }
    }
    return { color: 'default', label: '未同步', tip: '尚未同步到 NSBC（可点击「重同步」）' }
  }

  const columns: TableColumnsType<RouteRule> = [
    {
      title: '名称',
      dataIndex: 'detail_name',
      width: 200,
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.detail_name || row.match_re}</div>
          <div className="muted">
            {row.route_name ? `路由名 ${row.route_name}` : '未设置路由名'}
          </div>
        </div>
      ),
    },
    {
      title: '匹配表达式',
      dataIndex: 'match_re',
      width: 180,
      render: (v: string) => (
        <span className="mono" style={{ color: '#1677ff' }}>
          {v}
        </span>
      ),
    },
    {
      title: '目标 / app_chain',
      key: 'target',
      width: 290,
      render: (_: unknown, row) => (
        <div>
          <div className="mono">{targetOf(row.backend_name)}</div>
          <div className="muted mono">{appChainOf(row.backend_name)}</div>
        </div>
      ),
    },
    {
      title: '话术模板',
      dataIndex: 'template_id',
      width: 240,
      render: (v: number) => renderTemplate(v),
    },
    { title: '优先级', dataIndex: 'priority', width: 86, align: 'center' },
    {
      title: '启用',
      dataIndex: 'enabled',
      width: 86,
      align: 'center',
      render: (v: boolean) => <Tag color={v ? 'green' : 'default'}>{v ? '启用' : '停用'}</Tag>,
    },
    {
      title: 'NSBC 同步',
      key: 'sync',
      width: 120,
      align: 'center',
      render: (_: unknown, row) => {
        const s = syncInfo(row)
        return (
          <Tooltip title={s.tip}>
            <Tag color={s.color}>{s.label}</Tag>
          </Tooltip>
        )
      },
    },
    {
      title: '操作',
      key: 'action',
      width: 210,
      align: 'right',
      render: (_: unknown, row) => (
        <Space size={2}>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button
            type="link"
            size="small"
            icon={<SyncOutlined />}
            loading={resyncingId === row.route_id}
            onClick={() => void onResync(row)}
          >
            重同步
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => onDelete(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const testColumns: TableColumnsType<TestRow> = [
    { title: '规则', dataIndex: 'name', width: 160 },
    {
      title: '匹配表达式',
      dataIndex: 'match_re',
      width: 150,
      render: (v: string) => <span className="mono">{v}</span>,
    },
    { title: '优先级', dataIndex: 'priority', width: 78, align: 'center' },
    {
      title: '目标',
      dataIndex: 'target',
      width: 180,
      render: (v: string) => <span className="mono">{v}</span>,
    },
    {
      title: '结果',
      dataIndex: 'matched',
      width: 88,
      align: 'center',
      render: (v: boolean) => <Tag color={v ? 'green' : 'default'}>{v ? '命中' : '未命中'}</Tag>,
    },
    { title: '说明', dataIndex: 'reason' },
  ]

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      <Card
        size="small"
        title="呼入路由规则"
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={loading} onClick={() => void loadRules(page, pageSize)}>
              刷新
            </Button>
            <Button size="small" icon={<ThunderboltOutlined />} onClick={() => setTestOpen(true)}>
              规则测试
            </Button>
            <Button size="small" type="primary" icon={<PlusOutlined />} onClick={openCreate}>
              新增规则
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          <Space wrap size={8}>
            <Input
              allowClear
              prefix={<SearchOutlined />}
              placeholder="搜索路由（号码 / 名称 / 后端 / 模板）"
              style={{ width: 280 }}
              value={search}
              onChange={(e) => setSearch(e.target.value)}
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
          </Space>
          <Alert
            type="info"
            showIcon
            message="保存时自动在 NSBC 创建/更新 dialplan 规则：target=local:ai（不带场景名），场景由 ai_agent 按「呼入入口 + 被叫号」匹配。依赖 NSBC_BASE / NSBC_EXT_KEY 配置。"
          />
          {listErr && <Alert type="error" showIcon message={`加载路由规则失败：${listErr}`} />}
          {tplErr && <Alert type="warning" showIcon message={`加载话术模板失败：${tplErr}`} />}
          <Table<RouteRule>
            size="small"
            rowKey="route_id"
            columns={columns}
            dataSource={filteredRules}
            loading={loading}
            scroll={{ x: 1280 }}
            locale={{ emptyText: '暂无呼入路由，点击右上角「新增规则」开始' }}
            pagination={{
              current: page,
              pageSize,
              total,
              showSizeChanger: true,
              pageSizeOptions: [10, 20, 50, 100],
              showTotal: (t) => `共 ${t} 条`,
              onChange: (p, ps) => {
                if (ps !== pageSize) {
                  setPageSize(ps)
                  setPage(1)
                } else {
                  setPage(p)
                }
              },
            }}
          />
          <Typography.Text type="secondary" style={{ fontSize: 11 }}>
            「已同步」表示该规则在 NSBC 侧存在对应 dialplan rule（nsbc_rule_id 有值）；同步失败时可将鼠标移到状态标签查看原因。
          </Typography.Text>
        </Space>
      </Card>

      {/* 新建/编辑规则 */}
      <Modal
        open={dialogOpen}
        title={editing ? '编辑路由规则' : '新增路由规则'}
        okText="保存并同步"
        cancelText="取消"
        width={640}
        confirmLoading={saving}
        onOk={() => void onSave()}
        onCancel={() => setDialogOpen(false)}
        forceRender
      >
        <Form form={form} layout="vertical" preserve={false}>
          <Form.Item
            label="名称"
            name="detail_name"
            rules={[{ required: true, whitespace: true, message: '请输入规则名称' }]}
            tooltip="同步到 NSBC 时作为 dialplan 规则名"
          >
            <Input placeholder="如 客服线" maxLength={64} />
          </Form.Item>

          <Form.Item
            label="匹配表达式（正则）"
            name="match_re"
            rules={[
              { required: true, whitespace: true, message: '请输入匹配表达式' },
              {
                validator: async (_rule, value: string) => {
                  if (!value) return
                  try {
                    new RegExp(value)
                  } catch (e) {
                    throw new Error(`正则非法：${errText(e)}`)
                  }
                },
              },
            ]}
            tooltip="如 ^1001$ 或 ^400.*$"
          >
            <Input className="mono" placeholder="如 ^1001$ 或 ^400.*$" maxLength={255} />
          </Form.Item>

          <Form.Item
            label="话术模板"
            name="template_id"
            rules={[{ required: true, message: '请选择话术模板' }]}
          >
            <Select
              showSearch
              optionFilterProp="label"
              placeholder={templates.length ? '请选择话术模板' : '暂无话术模板，请先在「话术编排」创建'}
              options={templates.map((t) => {
                const label = t.scenario_name ? `${t.scenario_name} · ${t.name}` : t.name
                return { value: t.template_id, label: `${label} (v${t.version})` }
              })}
            />
          </Form.Item>

          <Form.Item
            label="呼入入口（sip profile）"
            name="profile_name"
            initialValue="internal"
            tooltip="internal=5060 分机/内网，external=5080 外线。dialplan 先按 profile 分区再匹配号码，同一号码可在两个入口进不同场景"
          >
            <Select
              options={[
                { value: 'internal', label: 'internal（5060）' },
                { value: 'external', label: 'external（5080）' },
              ]}
            />
          </Form.Item>

          <Form.Item
            label="AI Backend 名（决定目标）"
            name="backend_name"
            rules={[
              { pattern: BACKEND_RE, message: '只能包含字母/数字/下划线/短横线（≤64）' },
            ]}
            tooltip="保存后 dialplan target=local:ai；场景由 (profile, 被叫号) 在 ai_agent 侧匹配，backend 仅作日志/兼容标记"
          >
            <Input className="mono" placeholder="留空 = 场景 ID（如 scene-my16w087）" maxLength={64} />
          </Form.Item>

          <Alert
            type="info"
            showIcon
            style={{ marginBottom: 16 }}
            message={
              <div>
                <div>
                  目标：<span className="mono">{targetOf(backendWatch || 'default')}</span>
                </div>
                <div>
                  app_chain：<span className="mono">{appChainOf(backendWatch || 'default')}</span>
                </div>
              </div>
            }
          />

          <Space size={12} style={{ display: 'flex' }} align="start">
            <Form.Item
              label="优先级"
              name="priority"
              rules={[{ required: true, message: '请输入优先级' }]}
              style={{ flex: 1 }}
            >
              <InputNumber min={0} max={999} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item
              label="NSBC 租户 ID"
              name="nsbc_tenant_id"
              rules={[{ required: true, message: '请输入 NSBC 租户 ID' }]}
              style={{ flex: 1 }}
            >
              <InputNumber min={1} style={{ width: '100%' }} />
            </Form.Item>
          </Space>

          <Form.Item label="路由名称（描述）" name="route_name" tooltip="可选，用于分组/备注，如 customer">
            <Input placeholder="可选，如 customer" maxLength={64} />
          </Form.Item>

          <Form.Item label="启用该路由" name="enabled" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>
        </Form>
      </Modal>

      {/* 规则测试 */}
      <Modal
        open={testOpen}
        title="路由规则测试"
        width={860}
        onCancel={() => setTestOpen(false)}
        footer={
          <Space>
            <Button onClick={() => setTestOpen(false)}>关闭</Button>
            <Button type="primary" loading={testing} onClick={() => void runTest()}>
              开始测试
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={10} style={{ width: '100%' }}>
          <Alert
            type="info"
            showIcon
            message="按优先级从高到低，对启用中的规则依次调用 POST /route/test 做正则匹配，命中即停止。"
          />
          <Input
            addonBefore="被叫号码"
            value={testInput}
            onChange={(e) => setTestInput(e.target.value)}
            onPressEnter={() => void runTest()}
            placeholder="如 1001"
          />

          {testMsg && (
            <Alert type={testHit ? 'success' : 'warning'} showIcon message={testMsg} />
          )}

          {testHit && (
            <Descriptions size="small" column={1} bordered>
              <Descriptions.Item label="命中规则">{testHit.name}</Descriptions.Item>
              <Descriptions.Item label="匹配表达式">
                <span className="mono">{testHit.match_re}</span>
              </Descriptions.Item>
              <Descriptions.Item label="目标">
                <span className="mono">{testHit.target}</span>
              </Descriptions.Item>
              <Descriptions.Item label="app_chain">
                <span className="mono">{testHit.app_chain}</span>
              </Descriptions.Item>
              <Descriptions.Item label="优先级">{testHit.priority}</Descriptions.Item>
            </Descriptions>
          )}

          {testRows.length > 0 && (
            <Table<TestRow>
              size="small"
              rowKey="route_id"
              columns={testColumns}
              dataSource={testRows}
              pagination={false}
              scroll={{ x: 860 }}
            />
          )}
        </Space>
      </Modal>
    </Space>
  )
}
