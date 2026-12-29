import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Col,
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
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import { DeleteOutlined, EditOutlined, PlusOutlined, ReloadOutlined, SearchOutlined } from '@ant-design/icons'
import { api, dbBase, qs } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/**
 * 业务类型管理 —— 维护「业务大类 → 业务细分」两级字典。
 *
 * 场景管理里的「业务大类 / 业务细分」下拉取值来自本表；
 * 场景按名称引用（scenarios.biz_category / biz_grade 存名称），改字典名称不影响历史场景。
 */
interface BizTypeRow {
  biz_id: string
  tenant_id?: string | null
  name: string
  parent_id?: string | null
  level?: number | null
  code?: string | null
  sort_order?: number | null
  enabled?: boolean | null
  remark?: string | null
  created_at?: string | null
  updated_at?: string | null
}

interface BizTypeForm {
  parent_id?: string
  name: string
  code?: string
  sort_order: number
  enabled: boolean
  remark?: string
}

const LEVEL_OPTIONS = [
  { value: 1, label: '业务大类' },
  { value: 2, label: '业务细分' },
]

export default function BizTypes() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<BizTypeForm>()
  const base = tenantId ? dbBase(tenantId) : ''

  const [rows, setRows] = useState<BizTypeRow[]>([])
  const [loading, setLoading] = useState(false)
  const [saving, setSaving] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [levelFilter, setLevelFilter] = useState<number | undefined>(undefined)
  const [parentFilter, setParentFilter] = useState<string | undefined>(undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<BizTypeRow | null>(null)

  /** 字典规模很小（大类 + 细分通常 < 200），一次拉全量后本地过滤 */
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<BizTypeRow>>(
        `${base}/biz-types${qs({ page: 1, page_size: 200, order_by: 'sort_order ASC' })}`,
      )
      setRows(res.items || [])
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

  /** 大类列表（level=1），用于「上级大类」下拉与筛选 */
  const categoryRows = useMemo(
    () => rows.filter((r) => !r.parent_id).sort((a, b) => (a.sort_order || 0) - (b.sort_order || 0)),
    [rows],
  )

  const categoryOptions = useMemo(
    () => categoryRows.map((r) => ({ value: r.biz_id, label: r.name })),
    [categoryRows],
  )

  const nameOfCategory = useCallback(
    (id?: string | null) => {
      if (!id) return '—'
      return categoryRows.find((r) => r.biz_id === id)?.name || id
    },
    [categoryRows],
  )

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (levelFilter && Number(r.level ?? 1) !== levelFilter) return false
      if (parentFilter && r.parent_id !== parentFilter) return false
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (!q) return true
      return `${r.name} ${r.code || ''} ${r.remark || ''} ${r.biz_id}`.toLowerCase().includes(q)
    })
  }, [rows, search, levelFilter, parentFilter, statusFilter])

  const openCreate = (parentId?: string) => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      parent_id: parentId,
      name: '',
      code: '',
      sort_order: 100,
      enabled: true,
      remark: '',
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
      level: values.parent_id ? 2 : 1,
      code: (values.code || '').trim() || null,
      sort_order: Number(values.sort_order) || 100,
      enabled: !!values.enabled,
      remark: values.remark || '',
    }
    setSaving(true)
    try {
      if (editing) {
        await api.put(`${base}/biz-types/${encodeURIComponent(editing.biz_id)}`, payload)
        message.success('已保存')
      } else {
        await api.post(`${base}/biz-types`, { ...payload, biz_id: `bt-${Date.now().toString(36)}` })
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

  const remove = (row: BizTypeRow) => {
    const children = rows.filter((r) => r.parent_id === row.biz_id)
    modal.confirm({
      title: `删除「${row.name}」？`,
      content: children.length
        ? `该大类下还有 ${children.length} 个细分，删除会一并移除。`
        : '删除后场景里已选的历史值不受影响，但下拉不再出现该选项。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/biz-types/${encodeURIComponent(row.biz_id)}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const columns: ColumnsType<BizTypeRow> = [
    {
      title: '名称',
      dataIndex: 'name',
      render: (_: unknown, row) => (
        <span style={{ fontWeight: row.parent_id ? 400 : 600 }}>{row.name}</span>
      ),
    },
    {
      title: '层级',
      dataIndex: 'level',
      width: 110,
      render: (_: unknown, row) =>
        row.parent_id ? <Tag color="purple">业务细分</Tag> : <Tag color="geekblue">业务大类</Tag>,
    },
    {
      title: '上级大类',
      dataIndex: 'parent_id',
      width: 150,
      render: (_: unknown, row) => <span>{row.parent_id ? nameOfCategory(row.parent_id) : '—'}</span>,
    },
    {
      title: '编码',
      dataIndex: 'code',
      width: 150,
      render: (_: unknown, row) => (row.code ? <span className="mono">{row.code}</span> : '—'),
    },
    {
      title: '排序',
      dataIndex: 'sort_order',
      width: 80,
      align: 'center',
      render: (_: unknown, row) => <span className="muted">{row.sort_order ?? 100}</span>,
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 90,
      render: (_: unknown, row) =>
        row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>,
    },
    {
      title: '备注',
      dataIndex: 'remark',
      render: (_: unknown, row) => <span className="muted">{row.remark || '—'}</span>,
    },
    {
      title: '操作',
      width: 220,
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
          placeholder="搜索名称 / 编码 / 备注"
          style={{ width: 240 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="层级"
          style={{ width: 130 }}
          value={levelFilter}
          onChange={(v: number | undefined) => setLevelFilter(v)}
          options={LEVEL_OPTIONS}
        />
        <Select
          allowClear
          showSearch
          optionFilterProp="label"
          placeholder="上级大类"
          style={{ width: 160 }}
          value={parentFilter}
          onChange={(v: string | undefined) => setParentFilter(v)}
          options={categoryOptions}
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
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={() => openCreate()}>
          新建业务大类
        </Button>
        <span className="muted">场景管理里的「业务大类 / 业务细分」下拉即取自本页。</span>
      </Space>

      {!base && (
        <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />
      )}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<BizTypeRow>
        size="small"
        rowKey="biz_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        pagination={false}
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
        width={520}
      >
        <Form form={form} layout="vertical" size="small" style={{ paddingTop: 8 }}>
          <Form.Item
            name="parent_id"
            label="上级大类"
            extra="留空 = 新建业务大类；选择大类 = 在该大类下新增业务细分"
          >
            <Select allowClear showSearch optionFilterProp="label" placeholder="留空（作为业务大类）" options={categoryOptions} />
          </Form.Item>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="name" label="名称" rules={[{ required: true, message: '请输入名称' }]}>
                <Input maxLength={64} placeholder="如：教育 / 小学二年级" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="code" label="编码" extra="可选，对外接口/报表用">
                <Input maxLength={64} placeholder="edu / edu_g2" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="sort_order" label="排序" extra="数字越小越靠前">
                <InputNumber style={{ width: '100%' }} min={0} max={9999} />
              </Form.Item>
            </Col>
            <Col span={12}>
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
    </Card>
  )
}
