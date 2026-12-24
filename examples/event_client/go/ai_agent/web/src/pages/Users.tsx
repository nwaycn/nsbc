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
import { api, qs } from '../lib/api'
import { useAuth, useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 用户行（admin_users 表） */
interface UserRow {
  user_id: number
  username: string
  display_name?: string | null
  email?: string | null
  phone?: string | null
  role: string
  tenant_id?: string | null
  status?: string | null
  must_change_pw?: boolean | null
  last_login?: string | null
  created_at?: string | null
}

interface UserForm {
  username: string
  password: string
  display_name?: string
  email?: string
  role: string
  status: string
}

const ROLE_OPTIONS = [
  { value: 'tenant_admin', label: '租户管理员' },
  { value: 'operator', label: '运营' },
  { value: 'agent', label: '坐席' },
  { value: 'viewer', label: '只读访客' },
]

function fmtTime(v?: string | null): string {
  if (!v) return '—'
  const d = new Date(v)
  return Number.isNaN(d.getTime()) ? String(v) : d.toLocaleString('zh-CN', { hour12: false })
}

function roleColor(role: string): string {
  switch (role) {
    case 'super_admin':
      return 'red'
    case 'tenant_admin':
    case 'admin':
      return 'gold'
    case 'operator':
      return 'blue'
    case 'agent':
      return 'cyan'
    default:
      return 'default'
  }
}

export default function Users() {
  const { me } = useAuth()
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<UserForm>()

  const isSuperAdmin = me?.role === 'super_admin'
  const base = '/admin/v1/db/admin-users'

  const [rows, setRows] = useState<UserRow[]>([])
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [roleFilter, setRoleFilter] = useState<string | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<string | undefined>(undefined)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<UserRow | null>(null)
  const [saving, setSaving] = useState(false)

  const load = useCallback(async () => {
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<UserRow>>(`${base}${qs({ page: 1, page_size: 200, order_by: 'created_at DESC' })}`)
      // 租户管理员只看自己租户的用户；超管看全部
      const items = res.items || []
      const filtered = isSuperAdmin ? items : items.filter((u) => (u.tenant_id || '') === tenantId)
      setRows(filtered)
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载用户失败')
    } finally {
      setLoading(false)
    }
  }, [base, isSuperAdmin, tenantId])

  useEffect(() => {
    void load()
  }, [load])

  const filteredUsers = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (roleFilter && r.role !== roleFilter) return false
      if (statusFilter && (r.status || 'active') !== statusFilter) return false
      if (!q) return true
      return `${r.username || ''} ${r.display_name || ''} ${r.email || ''} ${r.phone || ''} ${r.tenant_id || ''}`
        .toLowerCase()
        .includes(q)
    })
  }, [rows, search, roleFilter, statusFilter])

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      username: '',
      password: '',
      display_name: '',
      email: '',
      role: 'operator',
      status: 'active',
    })
    setOpen(true)
  }

  const openEdit = (row: UserRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      username: row.username,
      password: '',  // 编辑时不改密码，留空=保持原密码
      display_name: row.display_name || '',
      email: row.email || '',
      role: row.role,
      status: row.status || 'active',
    })
    setOpen(true)
  }

  const submit = async () => {
    let values: UserForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    setSaving(true)
    try {
      if (editing) {
        // 编辑：不传 password（保持原密码）
        const payload: Record<string, unknown> = {
          username: editing.username,
          display_name: values.display_name || '',
          email: values.email || '',
          role: values.role,
          status: values.status,
        }
        if (values.password) payload.password = values.password
        await api.put(`${base}/${editing.user_id}`, payload)
        message.success('用户已更新')
      } else {
        // 新建
        await api.post(base, {
          username: values.username,
          password: values.password,
          display_name: values.display_name || '',
          email: values.email || '',
          role: values.role,
          tenant_id: isSuperAdmin ? null : tenantId,  // 租户管理员创建时自动归属当前租户
          status: values.status,
        })
        message.success('用户已创建')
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

  const remove = (row: UserRow) => {
    modal.confirm({
      title: `删除用户「${row.username}」？`,
      content: `该用户的会话将被同时吊销，不可恢复。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/${row.user_id}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const columns: ColumnsType<UserRow> = [
    {
      title: '用户',
      dataIndex: 'username',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.display_name || row.username}</div>
          <div className="muted">{row.username}</div>
        </div>
      ),
    },
    {
      title: '角色',
      dataIndex: 'role',
      width: 120,
      render: (_: unknown, row) => <Tag color={roleColor(row.role)}>{row.role}</Tag>,
    },
    {
      title: '租户',
      dataIndex: 'tenant_id',
      width: 120,
      render: (_: unknown, row) =>
        row.tenant_id ? <Tag color="purple">{row.tenant_id}</Tag> : <Tag>平台</Tag>,
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 100,
      render: (_: unknown, row) =>
        row.status === 'active' ? <Tag color="green">活跃</Tag> : <Tag color="default">停用</Tag>,
    },
    {
      title: '最后登录',
      dataIndex: 'last_login',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.last_login)}</span>,
    },
    {
      title: '操作',
      width: 160,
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
          placeholder="搜索用户（账号 / 姓名 / 邮箱 / 手机）"
          style={{ width: 260 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="角色"
          style={{ width: 140 }}
          value={roleFilter}
          onChange={(v: string | undefined) => setRoleFilter(v)}
          options={ROLE_OPTIONS}
        />
        <Select
          allowClear
          placeholder="状态"
          style={{ width: 110 }}
          value={statusFilter}
          onChange={(v: string | undefined) => setStatusFilter(v)}
          options={[
            { value: 'active', label: '活跃' },
            { value: 'disabled', label: '停用' },
          ]}
        />
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} onClick={openCreate}>
          新建用户
        </Button>
        <span className="muted">
          {isSuperAdmin ? '超管可管理全部用户' : `租户「${tenantId}」的用户`}
        </span>
      </Space>

      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<UserRow>
        size="small"
        rowKey="user_id"
        loading={loading}
        columns={columns}
        dataSource={filteredUsers}
        locale={{ emptyText: <Empty description={search ? '当前没有匹配的用户' : '暂无用户'} /> }}
        pagination={{ pageSize: 50, showTotal: (t) => `共 ${t} 个用户` }}
      />

      <Drawer
        open={open}
        width={520}
        forceRender
        title={editing ? `编辑用户 · ${editing.username}` : '新建用户'}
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
          <Form.Item name="username" label="用户名" rules={[{ required: true, message: '请输入用户名' }]}>
            <Input disabled={!!editing} placeholder="登录用户名" />
          </Form.Item>

          <Form.Item
            name="password"
            label={editing ? '新密码（留空=不改）' : '密码'}
            rules={editing ? [] : [{ required: true, min: 6, message: '密码至少 6 位' }]}
          >
            <Input.Password placeholder="至少 6 位" />
          </Form.Item>

          <Form.Item name="display_name" label="显示名称">
            <Input placeholder="例如 张三" />
          </Form.Item>

          <Form.Item name="email" label="邮箱">
            <Input placeholder="user@example.com" />
          </Form.Item>

          <Form.Item name="role" label="角色" rules={[{ required: true, message: '请选择角色' }]}>
            <Select options={ROLE_OPTIONS} />
          </Form.Item>

          <Form.Item name="status" label="状态">
            <Select
              options={[
                { value: 'active', label: '活跃' },
                { value: 'disabled', label: '停用' },
              ]}
            />
          </Form.Item>

          {!isSuperAdmin && (
            <Alert
              type="info"
              showIcon
              message="租户管理员创建的用户自动归属当前租户"
              style={{ marginTop: 8 }}
            />
          )}
        </Form>
      </Drawer>
    </Card>
  )
}
