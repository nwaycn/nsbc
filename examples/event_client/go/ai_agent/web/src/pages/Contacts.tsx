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
  Row,
  Select,
  Space,
  Table,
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
} from '@ant-design/icons'
import { api, dbBase, qs } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 联系人行（后端 contacts 表：主键 contact_id BIGSERIAL，租户级） */
interface ContactRow {
  contact_id: number
  tenant_id?: string
  phone?: string | null
  name?: string | null
  company?: string | null
  title?: string | null
  email?: string | null
  address?: string | null
  source?: string | null
  source_ref?: string | null
  /** TEXT[] 列 */
  tags?: string[] | null
  interest?: string | null
  last_contact_at?: string | null
  created_at?: string | null
  updated_at?: string | null
}

interface ContactForm {
  name: string
  phone?: string
  company?: string
  title?: string
  email?: string
  address?: string
  tags?: string[]
  interest?: string
  source?: string
}

interface Option {
  value: string
  label: string
}

const INTEREST_OPTIONS: Option[] = [
  { value: 'A', label: 'A 级 · 高意向' },
  { value: 'B', label: 'B 级 · 中等' },
  { value: 'C', label: 'C 级 · 低意向' },
  { value: 'D', label: 'D 级 · 拒绝' },
]

const SOURCE_OPTIONS: Option[] = [
  { value: 'manual', label: '手动录入' },
  { value: 'campaign', label: '呼叫任务' },
  { value: 'website', label: '官网表单' },
  { value: 'wechat', label: '微信公众号' },
  { value: 'import', label: '批量导入' },
]

const INTEREST_COLOR: Record<string, string> = { A: 'green', B: 'blue', C: 'gold', D: 'default' }

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

export default function Contacts() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<ContactForm>()

  const base = tenantId ? dbBase(tenantId) : ''

  const [rows, setRows] = useState<ContactRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<ContactRow | null>(null)
  const [saving, setSaving] = useState(false)

  // ===== 列表：服务端分页 =====
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<ContactRow>>(
        `${base}/contacts${qs({ page, page_size: pageSize, order_by: 'created_at DESC' })}`,
      )
      setRows(res.items || [])
      setTotal(res.total || 0)
    } catch (e) {
      setRows([])
      setTotal(0)
      setErr((e as Error).message || '加载联系人失败')
    } finally {
      setLoading(false)
    }
  }, [base, page, pageSize])

  useEffect(() => {
    void load()
  }, [load])

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    if (!q) return rows
    return rows.filter((r) =>
      `${r.name || ''} ${r.phone || ''} ${r.company || ''} ${r.email || ''}`.toLowerCase().includes(q),
    )
  }, [rows, search])

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: '新客户',
      phone: '',
      company: '',
      title: '',
      email: '',
      address: '',
      tags: [],
      interest: undefined,
      source: 'manual',
    })
    setOpen(true)
  }

  const openEdit = (row: ContactRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name || '',
      phone: row.phone || '',
      company: row.company || '',
      title: row.title || '',
      email: row.email || '',
      address: row.address || '',
      tags: row.tags || [],
      interest: row.interest || undefined,
      source: row.source || 'manual',
    })
    setOpen(true)
  }

  // ===== 保存：新建走 POST /db/contacts，编辑走 PUT /db/contacts/{id} =====
  const submit = async () => {
    if (!base) return
    let values: ContactForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    // source_ref / last_contact_at 不在表单里，编辑时原样回写（PUT 为全量覆盖）
    const payload = {
      phone: values.phone || null,
      name: values.name || null,
      company: values.company || null,
      title: values.title || null,
      email: values.email || null,
      address: values.address || null,
      source: values.source || null,
      source_ref: editing?.source_ref || null,
      tags: values.tags || [],
      interest: values.interest || null,
      last_contact_at: editing?.last_contact_at || null,
    }

    setSaving(true)
    try {
      if (editing) {
        await api.put(`${base}/contacts/${editing.contact_id}`, payload)
        message.success('联系人已保存')
      } else {
        await api.post(`${base}/contacts`, payload)
        message.success('联系人已创建')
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

  const remove = (row: ContactRow) => {
    modal.confirm({
      title: `删除联系人「${row.name || row.phone || row.contact_id}」？`,
      content: '删除后不可恢复，历史会话记录不受影响。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/contacts/${row.contact_id}`)
          message.success('已删除')
          if (editing?.contact_id === row.contact_id) {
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

  const columns: ColumnsType<ContactRow> = [
    {
      title: '姓名',
      dataIndex: 'name',
      width: 140,
      render: (_: unknown, row) => (
        <Space size={6}>
          <div
            style={{
              width: 24,
              height: 24,
              borderRadius: 12,
              background: '#1677ff',
              color: '#fff',
              display: 'grid',
              placeItems: 'center',
              fontSize: 12,
              flex: '0 0 auto',
            }}
          >
            {(row.name || row.phone || '?').slice(0, 1)}
          </div>
          <span>{row.name || '未命名'}</span>
        </Space>
      ),
    },
    {
      title: '电话',
      dataIndex: 'phone',
      width: 140,
      render: (_: unknown, row) => <span className="mono">{row.phone || '—'}</span>,
    },
    {
      title: '公司',
      dataIndex: 'company',
      width: 160,
      render: (_: unknown, row) => row.company || <span className="muted">—</span>,
    },
    {
      title: '职务',
      dataIndex: 'title',
      width: 120,
      render: (_: unknown, row) => row.title || <span className="muted">—</span>,
    },
    {
      title: '邮箱',
      dataIndex: 'email',
      width: 190,
      render: (_: unknown, row) => row.email || <span className="muted">—</span>,
    },
    {
      title: '标签',
      dataIndex: 'tags',
      width: 200,
      render: (_: unknown, row) => {
        const tags = row.tags || []
        if (!tags.length) return <span className="muted">—</span>
        return (
          <Space size={4} wrap>
            {tags.map((t) => (
              <Tag key={t}>{t}</Tag>
            ))}
          </Space>
        )
      },
    },
    {
      title: '意向',
      dataIndex: 'interest',
      width: 80,
      render: (_: unknown, row) =>
        row.interest ? <Tag color={INTEREST_COLOR[row.interest] || 'default'}>{row.interest}</Tag> : <span className="muted">—</span>,
    },
    {
      title: '来源',
      dataIndex: 'source',
      width: 110,
      render: (_: unknown, row) => <Tag>{labelOf(SOURCE_OPTIONS, row.source)}</Tag>,
    },
    {
      title: '上次联系',
      dataIndex: 'last_contact_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.last_contact_at)}</span>,
    },
    {
      title: '操作',
      width: 150,
      render: (_: unknown, row) => (
        <Space size={0}>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  return (
    <Card size="small" bordered={false}>
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索当前页（姓名 / 电话 / 公司 / 邮箱）"
          style={{ width: 280 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={openCreate}>
          新建联系人
        </Button>
        <span className="muted">分页走服务端；后端未提供搜索参数，搜索只过滤当前页。</span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<ContactRow>
        size="small"
        rowKey="contact_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        scroll={{ x: 1400 }}
        locale={{ emptyText: <Empty description={search ? '当前页没有匹配的联系人' : '暂无联系人，点击「新建联系人」创建'} /> }}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 位联系人`,
          onChange: (p, ps) => {
            setPage(ps === pageSize ? p : 1)
            setPageSize(ps)
          },
        }}
      />

      <Drawer
        open={open}
        width={600}
        forceRender
        title={editing ? `编辑联系人 · ${editing.name || editing.phone || editing.contact_id}` : '新建联系人'}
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
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="name" label="姓名" rules={[{ required: true, message: '请输入姓名' }]}>
                <Input maxLength={128} placeholder="张三" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="phone" label="电话">
                <Input maxLength={32} className="mono" placeholder="13800000000" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="company" label="公司">
                <Input maxLength={128} placeholder="某某科技有限公司" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="title" label="职务">
                <Input maxLength={64} placeholder="采购经理" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="email" label="邮箱" rules={[{ type: 'email', message: '邮箱格式不正确' }]}>
                <Input maxLength={128} placeholder="zhangsan@example.com" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="source" label="来源">
                <Select options={SOURCE_OPTIONS} />
              </Form.Item>
            </Col>
          </Row>

          <Form.Item name="address" label="地址">
            <Input maxLength={256} placeholder="省 / 市 / 详细地址" />
          </Form.Item>

          <Form.Item name="tags" label="标签" extra="输入后回车添加，例如 VIP / 跟进中 / 意向高">
            <Select mode="tags" tokenSeparators={[',', '，']} placeholder="添加标签" notFoundContent={null} />
          </Form.Item>

          <Form.Item name="interest" label="意向等级">
            <Select allowClear placeholder="未评估" options={INTEREST_OPTIONS} />
          </Form.Item>

          {editing && (
            <Alert
              type="info"
              showIcon
              message={`创建时间：${fmtTime(editing.created_at)} · 更新时间：${fmtTime(editing.updated_at)}`}
              description="上次联系时间与来源引用由系统写入，保存时原样保留。"
            />
          )}
        </Form>
      </Drawer>
    </Card>
  )
}
