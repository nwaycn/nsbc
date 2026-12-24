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
  Tag,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  ArrowLeftOutlined,
  DeleteOutlined,
  EditOutlined,
  FileSearchOutlined,
  PlusOutlined,
  ReloadOutlined,
  SaveOutlined,
  SearchOutlined,
  SyncOutlined,
} from '@ant-design/icons'
import { Link, useSearchParams } from 'react-router-dom'
import { api, dbBase, qs } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 知识库行（后端 knowledge_bases 表：主键 kb_id，归属到具体话术 scenario_id） */
interface KbRow {
  kb_id: string
  tenant_id?: string | null
  scenario_id?: string | null  // 知识库随话术
  name: string
  description?: string | null
  category?: string | null
  embedding_model?: string | null
  chunk_size?: number | null
  chunk_overlap?: number | null
  chunk_count?: number | null
  doc_count?: number | null
  index_status?: string | null
  last_indexed_at?: string | null
  enabled?: boolean | null
  created_at?: string | null
  updated_at?: string | null
}

/** 知识文档行（knowledge_documents 表：主键 doc_id，无 tenant_id 列 → 全局表） */
interface DocRow {
  doc_id: number
  kb_id: string
  title: string
  source_type?: string | null
  source_url?: string | null
  chunk_count?: number | null
  index_status?: string | null
  created_at?: string | null
}

interface KbForm {
  name: string
  description?: string
  category: string
  embedding_model?: string
  chunk_size: number
  chunk_overlap: number
  scenario_id?: string  // 归属话术
  enabled: boolean
}

interface Option {
  value: string
  label: string
}

interface ScenarioOption {
  scenario_id: string
  name?: string | null
  display_name?: string | null
}

const CATEGORY_OPTIONS: Option[] = [
  { value: 'product', label: '产品手册' },
  { value: 'faq', label: '常见问题' },
  { value: 'policy', label: '政策法规' },
  { value: 'knowledge', label: '通用知识' },
  { value: 'custom', label: '自定义' },
]

/** 索引状态：后端默认 ready，历史数据可能出现 pending / indexing / indexed / failed */
function indexStatusMeta(status?: string | null): { color: string; text: string } {
  switch (status) {
    case 'ready':
    case 'indexed':
      return { color: 'green', text: '已索引' }
    case 'indexing':
    case 'building':
    case 'chunking':
    case 'embedding':
      return { color: 'gold', text: '索引中' }
    case 'failed':
      return { color: 'red', text: '索引失败' }
    case 'pending':
      return { color: 'default', text: '待索引' }
    default:
      return { color: 'default', text: status || '未知' }
  }
}

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

export default function Knowledge() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<KbForm>()
  const [searchParams] = useSearchParams()

  const base = tenantId ? dbBase(tenantId) : ''
  /** 场景上下文：从「场景管理」行的「知识库」按钮进入时带 ?scenario=xxx */
  const scenarioParam = searchParams.get('scenario') || ''

  const [rows, setRows] = useState<KbRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [scenarioFilter, setScenarioFilter] = useState<string | undefined>(scenarioParam || undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)
  const [scenarios, setScenarios] = useState<ScenarioOption[]>([])

  // URL 上的场景参数变化时同步筛选
  useEffect(() => {
    if (scenarioParam) setScenarioFilter(scenarioParam)
  }, [scenarioParam])

  // 拉话术列表（用于归属下拉 + 列表筛选）
  useEffect(() => {
    if (!base) return
    api
      .get<PageResult<ScenarioOption>>(`${base}/scenarios${qs({ page: 1, page_size: 200 })}`)
      .then((r) => setScenarios(r.items || []))
      .catch(() => setScenarios([]))
  }, [base])

  const scenarioLabel = useCallback(
    (sid?: string | null) => {
      if (!sid) return '—'
      const hit = scenarios.find((s) => s.scenario_id === sid)
      return hit?.display_name || hit?.name || sid
    },
    [scenarios],
  )

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<KbRow | null>(null)
  const [saving, setSaving] = useState(false)

  const [docKb, setDocKb] = useState<KbRow | null>(null)
  const [docs, setDocs] = useState<DocRow[]>([])
  const [docsLoading, setDocsLoading] = useState(false)
  const [docsErr, setDocsErr] = useState('')

  // ===== 知识库列表：服务端分页 =====
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<KbRow>>(
        `${base}/knowledge-bases${qs({ page, page_size: pageSize, order_by: 'created_at DESC' })}`,
      )
      setRows(res.items || [])
      setTotal(res.total || 0)
    } catch (e) {
      setRows([])
      setTotal(0)
      setErr((e as Error).message || '加载知识库失败')
    } finally {
      setLoading(false)
    }
  }, [base, page, pageSize])

  useEffect(() => {
    void load()
  }, [load])

  const filtered = useMemo(() => {
    let list = rows
    if (scenarioFilter) list = list.filter((r) => r.scenario_id === scenarioFilter)
    if (statusFilter === 'enabled') list = list.filter((r) => r.enabled !== false)
    if (statusFilter === 'disabled') list = list.filter((r) => r.enabled === false)
    const q = search.trim().toLowerCase()
    if (!q) return list
    return list.filter((r) => `${r.name || ''} ${r.description || ''} ${r.kb_id}`.toLowerCase().includes(q))
  }, [rows, search, scenarioFilter, statusFilter])

  // ===== 文档列表：knowledge_documents 无 tenant_id 列，属全局表，按 kb_id 过滤 =====
  const loadDocs = useCallback(async (kb: KbRow) => {
    setDocsLoading(true)
    setDocsErr('')
    try {
      const res = await api.get<PageResult<DocRow>>(
        `/admin/v1/db/knowledge-documents${qs({ page: 1, page_size: 200, order_by: 'created_at DESC' })}`,
      )
      setDocs((res.items || []).filter((d) => d.kb_id === kb.kb_id))
    } catch (e) {
      setDocs([])
      setDocsErr((e as Error).message || '加载文档失败')
    } finally {
      setDocsLoading(false)
    }
  }, [])

  const openDocs = (kb: KbRow) => {
    setDocKb(kb)
    setDocs([])
    void loadDocs(kb)
  }

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: '新建知识库',
      description: '',
      category: 'faq',
      embedding_model: 'text-embedding-3-small',
      chunk_size: 512,
      chunk_overlap: 64,
      scenario_id: scenarioFilter || undefined,
      enabled: true,
    })
    setOpen(true)
  }

  const openEdit = (row: KbRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name || '',
      description: row.description || '',
      category: row.category || 'faq',
      embedding_model: row.embedding_model || '',
      chunk_size: row.chunk_size ?? 512,
      chunk_overlap: row.chunk_overlap ?? 64,
      scenario_id: row.scenario_id || undefined,
      enabled: row.enabled !== false,
    })
    setOpen(true)
  }

  // ===== 保存：新建走 POST /db/knowledge-bases，编辑走 PUT /db/knowledge-bases/{id} =====
  const submit = async () => {
    if (!base) return
    let values: KbForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    // 统计列与索引状态不由表单维护，编辑时必须原样回写，避免被覆盖为 0
    const payload = (id: string, prev: KbRow | null) => ({
      kb_id: id,
      name: (values.name || '').trim(),
      description: values.description || '',
      category: values.category,
      embedding_model: values.embedding_model || '',
      chunk_size: values.chunk_size ?? 512,
      chunk_overlap: values.chunk_overlap ?? 64,
      scenario_id: values.scenario_id || null,  // 归属话术（可空=平台公共库）
      chunk_count: prev?.chunk_count ?? 0,
      doc_count: prev?.doc_count ?? 0,
      index_status: prev?.index_status || 'pending',
      last_indexed_at: prev?.last_indexed_at || null,
      enabled: !!values.enabled,
    })

    setSaving(true)
    try {
      if (editing) {
        await api.put(`${base}/knowledge-bases/${encodeURIComponent(editing.kb_id)}`, payload(editing.kb_id, editing))
        message.success('知识库已保存')
      } else {
        const id = `kb-${Date.now().toString(36)}`
        await api.post(`${base}/knowledge-bases`, payload(id, null))
        message.success('知识库已创建')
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

  /** 重新索引：仅 PATCH 索引状态，后端索引任务异步执行 */
  const reindex = async (row: KbRow) => {
    try {
      await api.patch(`${base}/knowledge-bases/${encodeURIComponent(row.kb_id)}`, { index_status: 'indexing' })
      message.success('索引任务已提交（异步进行中）')
      await load()
    } catch (e) {
      message.error((e as Error).message || '提交索引失败')
    }
  }

  const remove = (row: KbRow) => {
    modal.confirm({
      title: `删除知识库「${row.name}」？`,
      content: `库内文档与切片会级联删除，且不可恢复（kb_id: ${row.kb_id}）。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/knowledge-bases/${encodeURIComponent(row.kb_id)}`)
          message.success('已删除')
          if (editing?.kb_id === row.kb_id) {
            setOpen(false)
            setEditing(null)
          }
          if (docKb?.kb_id === row.kb_id) setDocKb(null)
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const columns: ColumnsType<KbRow> = [
    {
      title: '知识库',
      dataIndex: 'name',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.name}</div>
          <div className="muted">{row.description || '—'}</div>
        </div>
      ),
    },
    {
      title: '知识库 ID',
      dataIndex: 'kb_id',
      width: 160,
      render: (_: unknown, row) => <span className="mono">{row.kb_id}</span>,
    },
    {
      title: '归属话术',
      dataIndex: 'scenario_id',
      width: 160,
      render: (_: unknown, row) =>
        row.scenario_id ? <Tag color="purple">{scenarioLabel(row.scenario_id)}</Tag> : <Tag>公共库</Tag>,
    },
    {
      title: '分类',
      dataIndex: 'category',
      width: 110,
      render: (_: unknown, row) => <Tag color="blue">{labelOf(CATEGORY_OPTIONS, row.category)}</Tag>,
    },
    {
      title: '文档 / 切片',
      dataIndex: 'doc_count',
      width: 120,
      render: (_: unknown, row) => (
        <span>
          {row.doc_count ?? 0} / {row.chunk_count ?? 0}
        </span>
      ),
    },
    {
      title: '索引状态',
      dataIndex: 'index_status',
      width: 110,
      render: (_: unknown, row) => {
        const meta = indexStatusMeta(row.index_status)
        return <Tag color={meta.color}>{meta.text}</Tag>
      },
    },
    {
      title: '启用',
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
      width: 260,
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button type="link" size="small" icon={<FileSearchOutlined />} onClick={() => openDocs(row)}>
            文档
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" icon={<SyncOutlined />} onClick={() => void reindex(row)}>
            重新索引
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const docColumns: ColumnsType<DocRow> = [
    {
      title: '文档标题',
      dataIndex: 'title',
      render: (_: unknown, row) => <span>{row.title || '—'}</span>,
    },
    {
      title: 'doc_id',
      dataIndex: 'doc_id',
      width: 90,
      render: (_: unknown, row) => <span className="mono">{row.doc_id}</span>,
    },
    {
      title: '来源',
      dataIndex: 'source_type',
      width: 100,
      render: (_: unknown, row) => <Tag>{row.source_type || 'manual'}</Tag>,
    },
    { title: '切片数', dataIndex: 'chunk_count', width: 90, render: (_: unknown, row) => row.chunk_count ?? 0 },
    {
      title: '状态',
      dataIndex: 'index_status',
      width: 110,
      render: (_: unknown, row) => {
        const meta = indexStatusMeta(row.index_status)
        return <Tag color={meta.color}>{meta.text}</Tag>
      },
    },
    {
      title: '创建时间',
      dataIndex: 'created_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.created_at)}</span>,
    },
  ]

  return (
    <Card size="small" bordered={false}>
      {scenarioParam && (
        <Alert
          type="info"
          showIcon
          style={{ marginBottom: 12 }}
          message={
            <span>
              当前场景：<b>{scenarioLabel(scenarioParam)}</b>
              <Link to="/scenes" style={{ marginLeft: 12 }}>
                <ArrowLeftOutlined /> 返回场景管理
              </Link>
            </span>
          }
          description="知识库随场景走：新建时会自动归属到该场景。一个场景只使用「关联知识库」里指定的那一个库，多库请在该场景编辑页切换。"
        />
      )}
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索当前页（名称 / 描述 / ID）"
          style={{ width: 260 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="按话术筛选"
          style={{ width: 200 }}
          value={scenarioFilter}
          onChange={(v) => setScenarioFilter(v || undefined)}
          options={scenarios.map((s) => ({
            value: s.scenario_id,
            label: s.display_name || s.name || s.scenario_id,
          }))}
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
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={openCreate}>
          新建知识库
        </Button>
        <span className="muted">分页走服务端；搜索与筛选只过滤当前页。</span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<KbRow>
        size="small"
        rowKey="kb_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        locale={{ emptyText: <Empty description={search ? '当前页没有匹配的知识库' : '暂无知识库，点击「新建知识库」创建'} /> }}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 个知识库`,
          onChange: (p, ps) => {
            setPage(ps === pageSize ? p : 1)
            setPageSize(ps)
          },
        }}
      />

      {/* 编辑 / 新建 */}
      <Drawer
        open={open}
        width={600}
        forceRender
        title={editing ? `编辑知识库 · ${editing.name}` : '新建知识库'}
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
          <Form.Item name="name" label="知识库名称" rules={[{ required: true, message: '请输入知识库名称' }]}>
            <Input maxLength={128} placeholder="例如：产品手册" />
          </Form.Item>

          <Form.Item name="description" label="描述">
            <Input.TextArea rows={2} maxLength={512} placeholder="这个知识库涵盖什么内容" />
          </Form.Item>

          <Form.Item
            name="scenario_id"
            label="归属话术"
            extra="知识库随话术走：删掉话术会级联清空此库。留空=平台公共库。"
          >
            <Select
              allowClear
              placeholder="选择归属话术（可空=公共库）"
              options={scenarios.map((s) => ({
                value: s.scenario_id,
                label: s.display_name || s.name || s.scenario_id,
              }))}
            />
          </Form.Item>

          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="category" label="分类" rules={[{ required: true, message: '请选择分类' }]}>
                <Select options={CATEGORY_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="embedding_model" label="Embedding 模型" extra="例如 text-embedding-3-small / bge-m3">
                <Input placeholder="text-embedding-3-small" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="chunk_size" label="切片大小" extra="单个切片字符数">
                <InputNumber min={100} max={4000} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="chunk_overlap" label="重叠字数" extra="相邻切片重叠字符数">
                <InputNumber min={0} max={1000} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
          </Row>

          <Form.Item name="enabled" label="启用此知识库" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>

          {editing && (
            <Alert
              type="info"
              showIcon
              message={`当前索引状态：${indexStatusMeta(editing.index_status).text}，最近索引：${fmtTime(editing.last_indexed_at)}`}
              description="文档数与切片数由后端统计，保存时原样保留；重新建立索引请使用列表里的「重新索引」。"
            />
          )}
        </Form>
      </Drawer>

      {/* 关联文档 */}
      <Drawer
        open={!!docKb}
        width={760}
        title={docKb ? `文档 · ${docKb.name}` : '文档'}
        onClose={() => setDocKb(null)}
        extra={
          <Space>
            <Button icon={<ReloadOutlined />} loading={docsLoading} onClick={() => docKb && void loadDocs(docKb)}>
              刷新
            </Button>
            {docKb && (
              <Button icon={<SyncOutlined />} onClick={() => void reindex(docKb)}>
                重新索引
              </Button>
            )}
          </Space>
        }
      >
        {docKb && (
          <Descriptions size="small" column={2} bordered style={{ marginBottom: 12 }}>
            <Descriptions.Item label="知识库 ID">
              <span className="mono">{docKb.kb_id}</span>
            </Descriptions.Item>
            <Descriptions.Item label="索引状态">
              <Tag color={indexStatusMeta(docKb.index_status).color}>{indexStatusMeta(docKb.index_status).text}</Tag>
            </Descriptions.Item>
            <Descriptions.Item label="文档数">{docKb.doc_count ?? 0}</Descriptions.Item>
            <Descriptions.Item label="切片数">{docKb.chunk_count ?? 0}</Descriptions.Item>
            <Descriptions.Item label="最近索引">{fmtTime(docKb.last_indexed_at)}</Descriptions.Item>
            <Descriptions.Item label="Embedding">{docKb.embedding_model || '—'}</Descriptions.Item>
          </Descriptions>
        )}

        {docsErr && (
          <Alert
            type="error"
            showIcon
            style={{ marginBottom: 12 }}
            message={`读取文档失败：${docsErr}`}
            description="knowledge_documents 无 tenant_id 列，后端按全局表注册（/admin/v1/db/knowledge-documents），需要 super_admin 权限。"
          />
        )}

        <Table<DocRow>
          size="small"
          rowKey="doc_id"
          loading={docsLoading}
          columns={docColumns}
          dataSource={docs}
          locale={{ emptyText: <Empty description="该知识库暂无文档，可通过上传或 API 添加" /> }}
          pagination={{ pageSize: 10, showSizeChanger: false, showTotal: (t) => `共 ${t} 篇文档` }}
        />
      </Drawer>
    </Card>
  )
}
