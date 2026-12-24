import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Drawer,
  Empty,
  Form,
  Input,
  InputNumber,
  Select,
  Space,
  Switch,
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
import { api, qs } from '../lib/api'
import type { PageResult } from '../lib/types'

/** 租户行（tenants 表，平台级表 super_admin 才可见） */
interface TenantRow {
  tenant_id: string
  name: string
  display_name?: string | null
  api_key?: string | null
  max_concurrent?: number | null
  seat_limit?: number | null
  time_zone?: string | null
  locale?: string | null
  enabled?: boolean | null
  status?: string | null
  plan?: string | null
  industry?: string | null
  contact?: string | null
  phone?: string | null
  email?: string | null
  created_at?: string | null
  updated_at?: string | null
}

interface TenantForm {
  tenant_id: string
  name: string
  display_name?: string
  max_concurrent: number
  seat_limit: number
  time_zone: string
  locale: string
  plan: string
  enabled: boolean
}

const PLAN_OPTIONS = [
  { value: 'free', label: '免费版' },
  { value: 'pro', label: '专业版' },
  { value: 'enterprise', label: '企业版' },
]

function fmtTime(v?: string | null): string {
  if (!v) return '—'
  const d = new Date(v)
  return Number.isNaN(d.getTime()) ? String(v) : d.toLocaleString('zh-CN', { hour12: false })
}

/** 生成随机 api_key */
function genApiKey(): string {
  const chars = 'abcdefghijklmnopqrstuvwxyz0123456789'
  let s = 'sk-'
  for (let i = 0; i < 24; i++) s += chars[Math.floor(Math.random() * chars.length)]
  return s
}

export default function Tenants() {
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<TenantForm>()

  const [rows, setRows] = useState<TenantRow[]>([])
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [planFilter, setPlanFilter] = useState<string | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<TenantRow | null>(null)
  const [saving, setSaving] = useState(false)

  const load = useCallback(async () => {
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<TenantRow>>(
        `/admin/v1/db/tenants${qs({ page: 1, page_size: 200, order_by: 'created_at DESC' })}`,
      )
      setRows(res.items || [])
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载租户失败')
    } finally {
      setLoading(false)
    }
  }, [])

  useEffect(() => {
    void load()
  }, [load])

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (planFilter && r.plan !== planFilter) return false
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (!q) return true
      return `${r.tenant_id} ${r.name || ''} ${r.display_name || ''} ${r.contact || ''} ${r.phone || ''} ${r.email || ''} ${r.industry || ''}`
        .toLowerCase()
        .includes(q)
    })
  }, [rows, search, planFilter, statusFilter])

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      tenant_id: `t_${Date.now().toString(36)}`,
      name: '',
      display_name: '',
      max_concurrent: 20,
      seat_limit: 10,
      time_zone: 'Asia/Shanghai',
      locale: 'zh-CN',
      plan: 'pro',
      enabled: true,
    })
    setOpen(true)
  }

  const openEdit = (row: TenantRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      tenant_id: row.tenant_id,
      name: row.name || '',
      display_name: row.display_name || '',
      max_concurrent: row.max_concurrent ?? 20,
      seat_limit: row.seat_limit ?? 10,
      time_zone: row.time_zone || 'Asia/Shanghai',
      locale: row.locale || 'zh-CN',
      plan: row.plan || 'pro',
      enabled: row.enabled !== false,
    })
    setOpen(true)
  }

  const submit = async () => {
    let values: TenantForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    setSaving(true)
    try {
      if (editing) {
        // 编辑：tenant_id 是主键，不可改
        await api.put(`/admin/v1/db/tenants/${encodeURIComponent(editing.tenant_id)}`, {
          ...values,
          api_key: editing.api_key,
          status: editing.status || 'active',
        })
        message.success('租户已更新')
      } else {
        // 新建：自动生成 api_key
        await api.post('/admin/v1/db/tenants', {
          ...values,
          api_key: genApiKey(),
          status: 'active',
        })
        message.success('租户已创建')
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

  const remove = (row: TenantRow) => {
    modal.confirm({
      title: `删除租户「${row.name}」？`,
      content: `该租户下的话术、技能、知识库、外呼任务会全部级联删除，不可恢复。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`/admin/v1/db/tenants/${encodeURIComponent(row.tenant_id)}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const toggleEnabled = async (row: TenantRow, enabled: boolean) => {
    try {
      await api.patch(`/admin/v1/db/tenants/${encodeURIComponent(row.tenant_id)}`, { enabled })
      message.success(enabled ? '已启用' : '已停用')
      await load()
    } catch (e) {
      message.error((e as Error).message || '操作失败')
    }
  }

  const columns: ColumnsType<TenantRow> = [
    {
      title: '租户',
      dataIndex: 'name',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.display_name || row.name}</div>
          <div className="muted">{row.tenant_id}</div>
        </div>
      ),
    },
    {
      title: 'API Key',
      dataIndex: 'api_key',
      width: 200,
      render: (_: unknown, row) => <span className="mono">{row.api_key || '—'}</span>,
    },
    {
      title: '计划',
      dataIndex: 'plan',
      width: 100,
      render: (_: unknown, row) => {
        const hit = PLAN_OPTIONS.find((p) => p.value === row.plan)
        return <Tag color={row.plan === 'enterprise' ? 'gold' : 'blue'}>{hit?.label || row.plan || '—'}</Tag>
      },
    },
    {
      title: '并发上限',
      dataIndex: 'max_concurrent',
      width: 100,
      render: (_: unknown, row) => row.max_concurrent ?? '—',
    },
    {
      title: '坐席数',
      dataIndex: 'seat_limit',
      width: 90,
      render: (_: unknown, row) => row.seat_limit ?? '—',
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 110,
      render: (_: unknown, row) => {
        const enabled = row.enabled !== false  // null/undefined/true 都视为启用
        return enabled ? (
          <Switch size="small" checked onChange={(v) => void toggleEnabled(row, v)} />
        ) : (
          <Tag color="default">停用</Tag>
        )
      },
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.updated_at)}</span>,
    },
    {
      title: '操作',
      width: 180,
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
          placeholder="搜索租户（ID / 名称 / 联系人 / 电话）"
          style={{ width: 260 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="套餐"
          style={{ width: 130 }}
          value={planFilter}
          onChange={(v: string | undefined) => setPlanFilter(v)}
          options={PLAN_OPTIONS}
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
        <Button type="primary" icon={<PlusOutlined />} onClick={openCreate}>
          新建租户
        </Button>
        <span className="muted">仅 super_admin 可管理；tenant_id 创建后不可修改。</span>
      </Space>

      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<TenantRow>
        size="small"
        rowKey="tenant_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        locale={{ emptyText: <Empty description={search ? '当前没有匹配的租户' : '暂无租户'} /> }}
        pagination={{
          pageSize: 50,
          showTotal: (t) => `共 ${t} 个租户`,
        }}
      />

      <Drawer
        open={open}
        width={520}
        forceRender
        title={editing ? `编辑租户 · ${editing.name}` : '新建租户'}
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
          <Form.Item
            name="tenant_id"
            label="租户 ID"
            rules={[{ required: true, message: '请输入租户 ID' }]}
            extra="创建后不可修改"
          >
            <Input disabled={!!editing} placeholder="t_xxx" />
          </Form.Item>

          <Form.Item name="name" label="内部标识" rules={[{ required: true, message: '请输入内部标识' }]}>
            <Input placeholder="例如 acme" />
          </Form.Item>

          <Form.Item name="display_name" label="显示名称">
            <Input placeholder="例如 Acme 科技有限公司" />
          </Form.Item>

          <Form.Item name="plan" label="套餐">
            <Select options={PLAN_OPTIONS} />
          </Form.Item>

          <Space size={12} style={{ display: 'flex' }}>
            <Form.Item name="max_concurrent" label="并发上限" style={{ flex: 1 }}>
              <InputNumber min={1} max={1000} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item name="seat_limit" label="坐席数" style={{ flex: 1 }}>
              <InputNumber min={1} max={500} style={{ width: '100%' }} />
            </Form.Item>
          </Space>

          <Space size={12} style={{ display: 'flex' }}>
            <Form.Item name="time_zone" label="时区" style={{ flex: 1 }}>
              <Input placeholder="Asia/Shanghai" />
            </Form.Item>
            <Form.Item name="locale" label="语言" style={{ flex: 1 }}>
              <Input placeholder="zh-CN" />
            </Form.Item>
          </Space>

          <Form.Item name="enabled" label="启用此租户" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>
        </Form>
      </Drawer>
    </Card>
  )
}
