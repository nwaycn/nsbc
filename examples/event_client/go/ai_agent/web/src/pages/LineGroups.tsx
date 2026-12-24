import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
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
import { DeleteOutlined, EditOutlined, PlusOutlined, ReloadOutlined, SearchOutlined } from '@ant-design/icons'
import { api, dbBase, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 线路组行（表 line_groups） */
interface LineGroupRow {
  group_id: string
  tenant_id: string
  name: string
  route_group?: string | null
  trunk_ids?: string[] | null
  concurrent_limit: number
  max_share_per_trunk: number
  strategy: string
  enabled: boolean
  created_at?: string
  updated_at?: string
}

/** NSBC 可用中继（/line/available-trunks，实际来源 NSBC /ext/v1/trunks） */
interface TrunkOption {
  id: number
  name: string
  gateway_name?: string
  host?: string
  port?: number
  enabled?: boolean
  max_channels?: number
}

/** 弹窗表单值 */
interface GroupFormValues {
  name: string
  route_group?: string
  trunk_ids: string[]
  concurrent_limit: number
  max_share_per_trunk: number
  strategy: string
  enabled: boolean
}

const STRATEGY_OPTIONS = [
  { value: 'round_robin', label: '轮询' },
  { value: 'least_load', label: '最少负载' },
  { value: 'priority', label: '优先级' },
]

/** 默认表单值（与旧页一致） */
const DEFAULT_VALUES: GroupFormValues = {
  name: '',
  route_group: '',
  trunk_ids: [],
  concurrent_limit: 10,
  max_share_per_trunk: 5,
  strategy: 'round_robin',
  enabled: true,
}

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

function strategyLabel(s: string): string {
  return STRATEGY_OPTIONS.find((o) => o.value === s)?.label || s || '-'
}

/** 线路组：绑定 NSBC 中继，控制外呼并发与选路策略 */
export default function LineGroups() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<GroupFormValues>()

  const [rows, setRows] = useState<LineGroupRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [listErr, setListErr] = useState('')

  const [trunks, setTrunks] = useState<TrunkOption[]>([])
  const [trunkLoading, setTrunkLoading] = useState(false)
  const [trunkErr, setTrunkErr] = useState('')

  const [dialogOpen, setDialogOpen] = useState(false)
  const [editing, setEditing] = useState<LineGroupRow | null>(null)
  const [saving, setSaving] = useState(false)
  const [search, setSearch] = useState('')
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)

  /** 列表：服务端分页 */
  const loadGroups = useCallback(
    async (p: number, ps: number) => {
      if (!tenantId) return
      setLoading(true)
      setListErr('')
      try {
        const res = await api.get<PageResult<LineGroupRow>>(
          `${dbBase(tenantId)}/line-groups${qs({ page: p, page_size: ps, order_by: 'created_at DESC' })}`,
        )
        setRows(res.items || [])
        setTotal(res.total || 0)
      } catch (e) {
        setRows([])
        setTotal(0)
        setListErr(errText(e))
      } finally {
        setLoading(false)
      }
    },
    [tenantId],
  )

  /** 可用中继：实时来自 NSBC */
  const loadTrunks = useCallback(async () => {
    if (!tenantId) return
    setTrunkLoading(true)
    setTrunkErr('')
    try {
      const res = await api.get<{ items: TrunkOption[] }>(`${tenantBase(tenantId)}/line/available-trunks`)
      setTrunks(res.items || [])
    } catch (e) {
      setTrunks([])
      setTrunkErr(errText(e))
    } finally {
      setTrunkLoading(false)
    }
  }, [tenantId])

  useEffect(() => {
    void loadGroups(page, pageSize)
  }, [loadGroups, page, pageSize])

  useEffect(() => {
    void loadTrunks()
  }, [loadTrunks])

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return rows.filter((r) => {
      if (statusFilter === 'enabled' && r.enabled === false) return false
      if (statusFilter === 'disabled' && r.enabled !== false) return false
      if (!q) return true
      return `${r.group_id} ${r.name || ''} ${r.route_group || ''} ${(r.trunk_ids || []).join(' ')}`
        .toLowerCase()
        .includes(q)
    })
  }, [rows, search, statusFilter])

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue(DEFAULT_VALUES)
    setDialogOpen(true)
  }

  const openEdit = (row: LineGroupRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name,
      route_group: row.route_group || '',
      trunk_ids: [...(row.trunk_ids || [])],
      concurrent_limit: row.concurrent_limit,
      max_share_per_trunk: row.max_share_per_trunk,
      strategy: row.strategy || 'round_robin',
      enabled: row.enabled,
    })
    setDialogOpen(true)
  }

  const onSave = async () => {
    if (!tenantId) return
    let values: GroupFormValues
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    setSaving(true)
    try {
      const body = {
        group_id: editing ? editing.group_id : `lg_${Date.now().toString(36)}`,
        tenant_id: tenantId,
        name: values.name.trim(),
        route_group: values.route_group?.trim() ? values.route_group.trim() : null,
        trunk_ids: values.trunk_ids || [],
        concurrent_limit: values.concurrent_limit,
        max_share_per_trunk: values.max_share_per_trunk,
        strategy: values.strategy,
        enabled: values.enabled,
      }
      if (editing) {
        await api.put(`${dbBase(tenantId)}/line-groups/${encodeURIComponent(editing.group_id)}`, body)
        message.success('线路组已更新')
      } else {
        await api.post(`${dbBase(tenantId)}/line-groups`, body)
        message.success('线路组已创建')
      }
      setDialogOpen(false)
      await loadGroups(page, pageSize)
    } catch (e) {
      message.error(`保存失败：${errText(e)}`)
    } finally {
      setSaving(false)
    }
  }

  const onDelete = (row: LineGroupRow) => {
    modal.confirm({
      title: '删除线路组',
      content: `确认删除线路组「${row.name}」？该操作不可恢复。`,
      okText: '删除',
      cancelText: '取消',
      okButtonProps: { danger: true },
      onOk: async () => {
        try {
          await api.del(`${dbBase(tenantId)}/line-groups/${encodeURIComponent(row.group_id)}`)
          message.success('已删除')
          await loadGroups(page, pageSize)
        } catch (e) {
          message.error(`删除失败：${errText(e)}`)
        }
      },
    })
  }

  const trunkOptions = trunks.map((t) => ({
    value: t.name,
    label: [
      t.name,
      t.gateway_name ? `· ${t.gateway_name}` : '',
      t.host ? `(${t.host}${t.port ? `:${t.port}` : ''})` : '',
      t.enabled === false ? '[停用]' : '',
    ]
      .filter(Boolean)
      .join(' '),
  }))

  const columns: TableColumnsType<LineGroupRow> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 200,
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.name}</div>
          <div className="muted mono">{row.group_id}</div>
        </div>
      ),
    },
    {
      title: '路由组',
      dataIndex: 'route_group',
      width: 130,
      render: (v: string | null | undefined) => v || <span className="muted">-</span>,
    },
    {
      title: '绑定中继',
      dataIndex: 'trunk_ids',
      render: (v: string[] | null | undefined) => {
        const ids = v || []
        if (!ids.length) return <span className="muted">未绑定</span>
        return (
          <Space size={[4, 4]} wrap>
            {ids.map((t) => (
              <Tag key={t} color="blue" className="mono" style={{ marginInlineEnd: 0 }}>
                {t}
              </Tag>
            ))}
          </Space>
        )
      },
    },
    { title: '并发上限', dataIndex: 'concurrent_limit', width: 96, align: 'center' },
    { title: '每中继共享', dataIndex: 'max_share_per_trunk', width: 108, align: 'center' },
    {
      title: '策略',
      dataIndex: 'strategy',
      width: 110,
      align: 'center',
      render: (v: string) => <Tag>{strategyLabel(v)}</Tag>,
    },
    {
      title: '启用',
      dataIndex: 'enabled',
      width: 88,
      align: 'center',
      render: (v: boolean) => <Tag color={v ? 'green' : 'default'}>{v ? '启用' : '停用'}</Tag>,
    },
    {
      title: '操作',
      key: 'action',
      width: 150,
      align: 'right',
      render: (_: unknown, row) => (
        <Space size={4}>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => onDelete(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      <Card
        size="small"
        title="线路组"
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={trunkLoading} onClick={() => void loadTrunks()}>
              刷新中继
            </Button>
            <Button size="small" type="primary" icon={<PlusOutlined />} onClick={openCreate}>
              新建线路组
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          <Space wrap size={8}>
            <Input
              allowClear
              prefix={<SearchOutlined />}
              placeholder="搜索线路组（名称 / 路由组 / 中继）"
              style={{ width: 260 }}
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
            message="中继候选实时来自 NSBC 的 /ext/v1/trunks（经 /line/available-trunks 转发），绑定值为中继名称，外呼时作为 call_url 的 trunk 标识。"
          />
          {listErr && <Alert type="error" showIcon message={`加载线路组失败：${listErr}`} />}
          {trunkErr && (
            <Alert
              type="warning"
              showIcon
              message={`拉取 NSBC 中继失败：${trunkErr}`}
              description="请检查 NSBC_BASE / NSBC_EXT_KEY / NSBC_TENANT_ID 配置，或先在 NSBC 中配置中继。"
            />
          )}
          <Table<LineGroupRow>
            size="small"
            rowKey="group_id"
            columns={columns}
            dataSource={filtered}
            loading={loading}
            scroll={{ x: 980 }}
            locale={{ emptyText: '暂无线路组，点击右上角「新建线路组」开始' }}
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
            线路组本身存放在本系统数据库（表 line_groups）；保存后立即对新建的外呼任务生效。
          </Typography.Text>
        </Space>
      </Card>

      <Modal
        open={dialogOpen}
        title={editing ? '编辑线路组' : '新建线路组'}
        okText="保存"
        cancelText="取消"
        confirmLoading={saving}
        onOk={() => void onSave()}
        onCancel={() => setDialogOpen(false)}
        width={640}
        forceRender
      >
        <Form form={form} layout="vertical" preserve={false}>
          <Form.Item
            label="名称"
            name="name"
            rules={[{ required: true, whitespace: true, message: '请输入线路组名称' }]}
          >
            <Input placeholder="如 客服线" maxLength={64} />
          </Form.Item>

          <Form.Item label="路由组" name="route_group" tooltip="可选，用于路由规则按组选路，如 customer">
            <Input placeholder="可选，如 customer" maxLength={64} />
          </Form.Item>

          <Space size={12} style={{ display: 'flex' }} align="start">
            <Form.Item
              label="并发上限"
              name="concurrent_limit"
              rules={[{ required: true, message: '并发上限需 ≥1' }]}
              style={{ flex: 1 }}
            >
              <InputNumber min={1} max={100000} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item
              label="每中继最大共享"
              name="max_share_per_trunk"
              rules={[{ required: true, message: '每中继共享数需 ≥1' }]}
              style={{ flex: 1 }}
            >
              <InputNumber min={1} max={10000} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item label="选路策略" name="strategy" style={{ flex: 1 }}>
              <Select options={STRATEGY_OPTIONS} />
            </Form.Item>
          </Space>

          <Form.Item label="启用该线路组" name="enabled" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>

          <Space size={6} style={{ marginBottom: 4 }}>
            <span className="muted">中继候选来自 NSBC /ext/v1/trunks，共 {trunks.length} 个</span>
            <Button type="link" size="small" loading={trunkLoading} onClick={() => void loadTrunks()}>
              刷新
            </Button>
          </Space>

          <Form.Item label="绑定 NSBC 中继" name="trunk_ids" tooltip="绑定值为中继名称，可多选">
            <Select
              mode="multiple"
              allowClear
              showSearch
              optionFilterProp="label"
              loading={trunkLoading}
              placeholder={trunks.length ? '选择要绑定的中继（可多选）' : '暂无可选中继'}
              options={trunkOptions}
              notFoundContent={trunkLoading ? '加载中…' : '暂无中继可用'}
            />
          </Form.Item>

          {trunkErr && <Alert type="warning" showIcon message={`中继列表不可用：${trunkErr}`} />}

          {editing && (
            <Tooltip title="线路组主键由系统生成，不可修改">
              <Typography.Text type="secondary" className="mono" style={{ fontSize: 11 }}>
                group_id: {editing.group_id}
              </Typography.Text>
            </Tooltip>
          )}
        </Form>
      </Modal>
    </Space>
  )
}
