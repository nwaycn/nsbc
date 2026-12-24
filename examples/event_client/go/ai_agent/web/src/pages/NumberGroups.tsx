import { useCallback, useEffect, useState } from 'react'
import type { ChangeEvent } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Drawer,
  Form,
  Input,
  Modal,
  Select,
  Space,
  Statistic,
  Table,
  Tag,
  Typography,
} from 'antd'
import type { TableColumnsType } from 'antd'
import {
  DeleteOutlined,
  EditOutlined,
  ExportOutlined,
  ImportOutlined,
  PlusOutlined,
  ReloadOutlined,
} from '@ant-design/icons'
import { api, getToken, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 号码组 + 状态计数（GET /number/groups） */
interface NumberGroupStat {
  group_id: string
  tenant_id: string
  name: string
  description: string
  created_at?: string
  updated_at?: string
  total: number
  pending: number
  done: number
  failed: number
  dnc: number
}

/** 组内号码行（GET /number/groups/{id}/numbers） */
interface NumberRecordRow {
  record_id: number
  group_id?: string | null
  phone: string
  name: string
  status: string
  attempt: number
  last_result: string
}

/** 导入结果（POST /number/groups/{id}/import） */
interface ImportResult {
  inserted: number
  skipped: number
  invalid: number
  errors?: string[] | null
}

interface GroupFormValues {
  name: string
  description?: string
}

const STATUS_OPTIONS = [
  { value: '', label: '全部' },
  { value: 'pending', label: '待拨' },
  { value: 'dialing', label: '拨打中' },
  { value: 'done', label: '已完成' },
  { value: 'failed', label: '失败' },
  { value: 'dnc', label: '黑名单' },
]

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

function statusLabel(s: string): string {
  const map: Record<string, string> = {
    pending: '待拨',
    dialing: '拨打中',
    done: '已完成',
    success: '已完成',
    connected: '已接通',
    failed: '失败',
    dnc: '黑名单',
    do_not_call: '黑名单',
  }
  return map[s] || s || '-'
}

function statusColor(s: string): string {
  if (s === 'pending') return 'blue'
  if (s === 'dialing') return 'gold'
  if (s === 'done' || s === 'success' || s === 'connected') return 'green'
  if (s === 'failed') return 'red'
  if (s === 'dnc' || s === 'do_not_call') return 'default'
  return 'default'
}

function fmtTime(v?: string): string {
  if (!v) return '-'
  return v.replace('T', ' ').slice(0, 19)
}

/** 号码管理：号码组 CRUD + 组内号码明细（分页/筛选/导入/导出/批量） */
export default function NumberGroups() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [groupForm] = Form.useForm<GroupFormValues>()

  // ---- 号码组列表 ----
  const [groups, setGroups] = useState<NumberGroupStat[]>([])
  const [groupTotal, setGroupTotal] = useState(0)
  const [groupPage, setGroupPage] = useState(1)
  const [groupPageSize, setGroupPageSize] = useState(10)
  const [groupLoading, setGroupLoading] = useState(false)
  const [groupErr, setGroupErr] = useState('')

  // ---- 号码组弹窗 ----
  const [groupDialogOpen, setGroupDialogOpen] = useState(false)
  const [editingGroup, setEditingGroup] = useState<NumberGroupStat | null>(null)
  const [groupSaving, setGroupSaving] = useState(false)

  // ---- 组内号码抽屉 ----
  const [cur, setCur] = useState<NumberGroupStat | null>(null)
  const [drawerOpen, setDrawerOpen] = useState(false)
  const [numbers, setNumbers] = useState<NumberRecordRow[]>([])
  const [numTotal, setNumTotal] = useState(0)
  const [numPage, setNumPage] = useState(1)
  const [numPageSize, setNumPageSize] = useState(50)
  const [numStatus, setNumStatus] = useState('')
  const [keywordInput, setKeywordInput] = useState('')
  const [numKeyword, setNumKeyword] = useState('')
  const [numLoading, setNumLoading] = useState(false)
  const [numErr, setNumErr] = useState('')
  const [selectedIds, setSelectedIds] = useState<number[]>([])
  const [busy, setBusy] = useState(false)
  const [exporting, setExporting] = useState(false)

  // ---- 导入弹窗 ----
  const [importOpen, setImportOpen] = useState(false)
  const [csvText, setCsvText] = useState('')
  const [fileName, setFileName] = useState('')
  const [importing, setImporting] = useState(false)
  const [importResult, setImportResult] = useState<ImportResult | null>(null)

  /** 号码组列表：带服务端分页参数 */
  const loadGroups = useCallback(
    async (p: number, ps: number): Promise<NumberGroupStat[]> => {
      if (!tenantId) return []
      setGroupLoading(true)
      setGroupErr('')
      try {
        const res = await api.get<PageResult<NumberGroupStat>>(
          `${tenantBase(tenantId)}/number/groups${qs({ page: p, page_size: ps })}`,
        )
        const items = res.items || []
        setGroups(items)
        setGroupTotal(res.total || items.length)
        return items
      } catch (e) {
        setGroups([])
        setGroupTotal(0)
        setGroupErr(errText(e))
        return []
      } finally {
        setGroupLoading(false)
      }
    },
    [tenantId],
  )

  /** 组内号码：服务端分页 + 状态筛选 + 关键字 */
  const loadNumbers = useCallback(async () => {
    if (!tenantId || !cur) return
    setNumLoading(true)
    setNumErr('')
    setSelectedIds([])
    try {
      const res = await api.get<PageResult<NumberRecordRow>>(
        `${tenantBase(tenantId)}/number/groups/${encodeURIComponent(cur.group_id)}/numbers${qs({
          page: numPage,
          page_size: numPageSize,
          status: numStatus,
          keyword: numKeyword,
        })}`,
      )
      setNumbers(res.items || [])
      setNumTotal(res.total || 0)
    } catch (e) {
      setNumbers([])
      setNumTotal(0)
      setNumErr(errText(e))
    } finally {
      setNumLoading(false)
    }
  }, [tenantId, cur, numPage, numPageSize, numStatus, numKeyword])

  useEffect(() => {
    void loadGroups(groupPage, groupPageSize)
  }, [loadGroups, groupPage, groupPageSize])

  useEffect(() => {
    if (drawerOpen) void loadNumbers()
  }, [drawerOpen, loadNumbers])

  /** 写操作后同时刷新列表与当前组统计 */
  const refreshStats = async () => {
    const items = await loadGroups(groupPage, groupPageSize)
    if (cur) {
      const hit = items.find((g) => g.group_id === cur.group_id)
      if (hit) setCur(hit)
    }
  }

  // ===================== 号码组 CRUD =====================

  const openCreateGroup = () => {
    setEditingGroup(null)
    groupForm.resetFields()
    groupForm.setFieldsValue({ name: '', description: '' })
    setGroupDialogOpen(true)
  }

  const openEditGroup = (g: NumberGroupStat) => {
    setEditingGroup(g)
    groupForm.resetFields()
    groupForm.setFieldsValue({ name: g.name, description: g.description || '' })
    setGroupDialogOpen(true)
  }

  const saveGroup = async () => {
    if (!tenantId) return
    let values: GroupFormValues
    try {
      values = await groupForm.validateFields()
    } catch {
      return
    }
    setGroupSaving(true)
    try {
      const body = { name: values.name.trim(), description: values.description?.trim() || '' }
      if (editingGroup) {
        await api.put(`${tenantBase(tenantId)}/number/groups/${encodeURIComponent(editingGroup.group_id)}`, body)
        message.success('号码组已更新')
      } else {
        await api.post(`${tenantBase(tenantId)}/number/groups`, body)
        message.success('号码组已创建')
      }
      setGroupDialogOpen(false)
      await refreshStats()
    } catch (e) {
      message.error(`保存失败：${errText(e)}`)
    } finally {
      setGroupSaving(false)
    }
  }

  const removeGroup = (g: NumberGroupStat) => {
    modal.confirm({
      title: '删除号码组',
      content: `删除「${g.name}」及其全部号码（共 ${g.total} 条）？该操作不可恢复。`,
      okText: '删除',
      cancelText: '取消',
      okButtonProps: { danger: true },
      onOk: async () => {
        try {
          await api.del(`${tenantBase(tenantId)}/number/groups/${encodeURIComponent(g.group_id)}`)
          message.success('号码组已删除')
          if (cur?.group_id === g.group_id) {
            setDrawerOpen(false)
            setCur(null)
          }
          await refreshStats()
        } catch (e) {
          message.error(`删除失败：${errText(e)}`)
        }
      },
    })
  }

  const resetGroup = (g: NumberGroupStat) => {
    modal.confirm({
      title: '重置号码组',
      content: `将「${g.name}」组内号码重置为待拨（黑名单不受影响）？`,
      okText: '重置',
      cancelText: '取消',
      onOk: async () => {
        try {
          const res = await api.post<{ reset: number }>(
            `${tenantBase(tenantId)}/number/groups/${encodeURIComponent(g.group_id)}/reset`,
          )
          message.success(`已重置 ${res.reset || 0} 条`)
          await refreshStats()
          if (drawerOpen) await loadNumbers()
        } catch (e) {
          message.error(`重置失败：${errText(e)}`)
        }
      },
    })
  }

  // ===================== 组内号码 =====================

  const openDetail = (g: NumberGroupStat) => {
    setCur(g)
    setDrawerOpen(true)
    setNumPage(1)
    setNumStatus('')
    setKeywordInput('')
    setNumKeyword('')
    setSelectedIds([])
  }

  const applySearch = () => {
    setNumPage(1)
    setNumKeyword(keywordInput.trim())
  }

  const batchOp = (action: 'dnc' | 'reset' | 'delete') => {
    if (!tenantId || !cur || !selectedIds.length) return
    const run = async () => {
      setBusy(true)
      try {
        const res = await api.post<{ affected: number }>(
          `${tenantBase(tenantId)}/number/groups/${encodeURIComponent(cur.group_id)}/batch`,
          { action, record_ids: selectedIds },
        )
        message.success(`已处理 ${res.affected || 0} 条`)
        await loadNumbers()
        await refreshStats()
      } catch (e) {
        message.error(`批量操作失败：${errText(e)}`)
      } finally {
        setBusy(false)
      }
    }
    if (action === 'delete') {
      modal.confirm({
        title: '批量删除号码',
        content: `删除选中的 ${selectedIds.length} 个号码？该操作不可恢复。`,
        okText: '删除',
        cancelText: '取消',
        okButtonProps: { danger: true },
        onOk: run,
      })
      return
    }
    void run()
  }

  const openImport = () => {
    setImportOpen(true)
    setCsvText('')
    setFileName('')
    setImportResult(null)
  }

  const closeImport = () => {
    setImportOpen(false)
    setCsvText('')
    setFileName('')
    setImportResult(null)
  }

  const pickFile = (ev: ChangeEvent<HTMLInputElement>) => {
    const file = ev.target.files?.[0]
    if (!file) return
    setFileName(file.name)
    const reader = new FileReader()
    reader.onload = () => setCsvText(String(reader.result || ''))
    reader.readAsText(file, 'utf-8')
  }

  const doImport = async () => {
    if (!tenantId || !cur || !csvText.trim()) return
    setImporting(true)
    try {
      const res = await api.post<ImportResult>(
        `${tenantBase(tenantId)}/number/groups/${encodeURIComponent(cur.group_id)}/import`,
        { csv: csvText },
      )
      setImportResult(res)
      if (res.inserted > 0) message.success(`导入成功 ${res.inserted} 条`)
      else message.warning('没有新增号码（可能全部重复或格式错误）')
      setNumPage(1)
      await loadNumbers()
      await refreshStats()
    } catch (e) {
      message.error(`导入失败：${errText(e)}`)
    } finally {
      setImporting(false)
    }
  }

  /** 导出 CSV（带 Bearer 令牌拉取后触发下载） */
  const exportCsv = async () => {
    if (!tenantId || !cur) return
    setExporting(true)
    try {
      const res = await fetch(
        `${tenantBase(tenantId)}/number/groups/${encodeURIComponent(cur.group_id)}/export`,
        { headers: { Authorization: `Bearer ${getToken()}` } },
      )
      if (!res.ok) throw new Error(`HTTP ${res.status}`)
      const blob = await res.blob()
      const url = URL.createObjectURL(blob)
      const a = document.createElement('a')
      a.href = url
      a.download = `${cur.name || cur.group_id}.csv`
      a.click()
      URL.revokeObjectURL(url)
      message.success('已导出 CSV')
    } catch (e) {
      message.error(`导出失败：${errText(e)}`)
    } finally {
      setExporting(false)
    }
  }

  // ===================== 列定义 =====================

  const groupColumns: TableColumnsType<NumberGroupStat> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 220,
      render: (_: unknown, g) => (
        <div>
          <div style={{ fontWeight: 600 }}>{g.name}</div>
          <div className="muted mono">{g.group_id}</div>
        </div>
      ),
    },
    {
      title: '描述',
      dataIndex: 'description',
      render: (v: string) => v || <span className="muted">无描述</span>,
    },
    {
      title: '组内统计',
      key: 'stat',
      width: 330,
      render: (_: unknown, g) => (
        <Space size={[4, 4]} wrap>
          <Tag>总 {g.total}</Tag>
          <Tag color="blue">待拨 {g.pending}</Tag>
          <Tag color="green">成功 {g.done}</Tag>
          <Tag color="red">失败 {g.failed}</Tag>
          <Tag color="default">DNC {g.dnc}</Tag>
        </Space>
      ),
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (v?: string) => <span className="muted">{fmtTime(v)}</span>,
    },
    {
      title: '操作',
      key: 'action',
      width: 240,
      align: 'right',
      render: (_: unknown, g) => (
        <Space size={2} wrap>
          <Button type="link" size="small" onClick={() => openDetail(g)}>
            号码管理
          </Button>
          <Button type="link" size="small" onClick={() => resetGroup(g)}>
            重置
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEditGroup(g)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => removeGroup(g)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const numberColumns: TableColumnsType<NumberRecordRow> = [
    {
      title: '号码',
      dataIndex: 'phone',
      width: 160,
      render: (v: string) => <span className="mono">{v}</span>,
    },
    {
      title: '姓名',
      dataIndex: 'name',
      width: 140,
      render: (v: string) => v || <span className="muted">-</span>,
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 100,
      align: 'center',
      render: (v: string) => <Tag color={statusColor(v)}>{statusLabel(v)}</Tag>,
    },
    { title: '尝试', dataIndex: 'attempt', width: 80, align: 'center' },
    {
      title: '最近结果',
      dataIndex: 'last_result',
      render: (v: string) => <span className="muted">{v || '-'}</span>,
    },
  ]

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      <Card
        size="small"
        title="号码组"
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={groupLoading} onClick={() => void refreshStats()}>
              刷新
            </Button>
            <Button size="small" type="primary" icon={<PlusOutlined />} onClick={openCreateGroup}>
              新建号码组
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          {groupErr && <Alert type="error" showIcon message={`加载号码组失败：${groupErr}`} />}
          <Table<NumberGroupStat>
            size="small"
            rowKey="group_id"
            columns={groupColumns}
            dataSource={groups}
            loading={groupLoading}
            scroll={{ x: 1080 }}
            locale={{ emptyText: '暂无号码组，点击右上角「新建号码组」开始' }}
            pagination={{
              current: groupPage,
              pageSize: groupPageSize,
              total: groupTotal,
              showSizeChanger: true,
              pageSizeOptions: [10, 20, 50, 100],
              showTotal: (t) => `共 ${t} 个号码组`,
              onChange: (p, ps) => {
                if (ps !== groupPageSize) {
                  setGroupPageSize(ps)
                  setGroupPage(1)
                } else {
                  setGroupPage(p)
                }
              },
            }}
          />
        </Space>
      </Card>

      {/* 号码组新建/编辑 */}
      <Modal
        open={groupDialogOpen}
        title={editingGroup ? '编辑号码组' : '新建号码组'}
        okText="保存"
        cancelText="取消"
        confirmLoading={groupSaving}
        onOk={() => void saveGroup()}
        onCancel={() => setGroupDialogOpen(false)}
        forceRender
      >
        <Form form={groupForm} layout="vertical" preserve={false}>
          <Form.Item
            label="名称"
            name="name"
            rules={[{ required: true, whitespace: true, message: '请输入号码组名称' }]}
          >
            <Input placeholder="如 双十一名单" maxLength={64} />
          </Form.Item>
          <Form.Item label="描述" name="description">
            <Input placeholder="可选" maxLength={200} />
          </Form.Item>
        </Form>
      </Modal>

      {/* 组内号码明细 */}
      <Drawer
        open={drawerOpen}
        onClose={() => setDrawerOpen(false)}
        width={980}
        title={
          cur ? (
            <Space size={8}>
              <span>{cur.name}</span>
              <span className="muted mono">{cur.group_id}</span>
            </Space>
          ) : (
            '组内号码'
          )
        }
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={groupLoading} onClick={() => void refreshStats()}>
              刷新统计
            </Button>
            <Button size="small" icon={<ExportOutlined />} loading={exporting} onClick={() => void exportCsv()}>
              导出 CSV
            </Button>
            <Button size="small" type="primary" icon={<ImportOutlined />} onClick={openImport}>
              导入号码
            </Button>
          </Space>
        }
      >
        {cur && (
          <Space direction="vertical" size={12} style={{ width: '100%' }}>
            <div style={{ display: 'flex', gap: 32, flexWrap: 'wrap' }}>
              <Statistic title="总数" value={cur.total} />
              <Statistic title="待拨" value={cur.pending} valueStyle={{ color: '#1677ff' }} />
              <Statistic title="成功" value={cur.done} valueStyle={{ color: '#389e0d' }} />
              <Statistic title="失败" value={cur.failed} valueStyle={{ color: '#cf1322' }} />
              <Statistic title="DNC" value={cur.dnc} />
            </div>

            {numErr && <Alert type="error" showIcon message={`加载号码失败：${numErr}`} />}

            <Space wrap>
              <Select
                size="small"
                style={{ width: 120 }}
                value={numStatus}
                options={STATUS_OPTIONS}
                onChange={(v) => {
                  setNumStatus(v)
                  setNumPage(1)
                }}
              />
              <Input
                size="small"
                allowClear
                style={{ width: 200 }}
                placeholder="搜索号码/姓名"
                value={keywordInput}
                onChange={(e) => setKeywordInput(e.target.value)}
                onPressEnter={applySearch}
              />
              <Button size="small" onClick={applySearch}>
                查询
              </Button>
              <Button
                size="small"
                onClick={() => {
                  setKeywordInput('')
                  setNumKeyword('')
                  setNumStatus('')
                  setNumPage(1)
                }}
              >
                清空筛选
              </Button>
              {selectedIds.length > 0 && (
                <Space size={4}>
                  <span className="muted">已选 {selectedIds.length}</span>
                  <Button size="small" disabled={busy} onClick={() => batchOp('dnc')}>
                    标记黑名单
                  </Button>
                  <Button size="small" disabled={busy} onClick={() => batchOp('reset')}>
                    重置
                  </Button>
                  <Button size="small" danger disabled={busy} onClick={() => batchOp('delete')}>
                    删除
                  </Button>
                </Space>
              )}
            </Space>

            <Table<NumberRecordRow>
              size="small"
              rowKey="record_id"
              columns={numberColumns}
              dataSource={numbers}
              loading={numLoading}
              scroll={{ x: 760 }}
              locale={{ emptyText: '暂无号码，点击右上角「导入号码」添加' }}
              rowSelection={{
                selectedRowKeys: selectedIds,
                onChange: (keys) => setSelectedIds(keys as number[]),
              }}
              pagination={{
                current: numPage,
                pageSize: numPageSize,
                total: numTotal,
                showSizeChanger: true,
                pageSizeOptions: [20, 50, 100, 200],
                showTotal: (t) => `共 ${t} 条`,
                onChange: (p, ps) => {
                  if (ps !== numPageSize) {
                    setNumPageSize(ps)
                    setNumPage(1)
                  } else {
                    setNumPage(p)
                  }
                },
              }}
            />

            <Typography.Text type="secondary" style={{ fontSize: 11 }}>
              号码状态由外呼调度器更新（pending / dialing / done / failed / dnc）；重置只影响非黑名单号码。
            </Typography.Text>
          </Space>
        )}
      </Drawer>

      {/* 导入号码 */}
      <Modal
        open={importOpen}
        title="导入号码"
        onCancel={closeImport}
        width={680}
        footer={
          <Space>
            <Button onClick={closeImport}>关闭</Button>
            <Button type="primary" loading={importing} disabled={!csvText.trim()} onClick={() => void doImport()}>
              开始导入
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={10} style={{ width: '100%' }}>
          <Alert
            type="info"
            showIcon
            message="每行一个号码，或 号码,姓名；支持首行表头。自动去重，并清洗 +86 / 0086 前缀、空格与横线。"
          />
          <Space size={8}>
            <input type="file" accept=".csv,.txt" onChange={pickFile} />
            {fileName && <span className="muted">{fileName}</span>}
          </Space>
          <Input.TextArea
            rows={10}
            value={csvText}
            onChange={(e) => setCsvText(e.target.value)}
            className="mono"
            placeholder={'13800138000,张三\n13900139000,李四'}
          />
          {importResult && (
            <Alert
              type={importResult.inserted > 0 ? 'success' : 'warning'}
              showIcon
              message={`成功导入 ${importResult.inserted} 条，跳过重复 ${importResult.skipped} 条，格式错误 ${importResult.invalid} 条`}
              description={
                importResult.errors && importResult.errors.length ? (
                  <div style={{ maxHeight: 160, overflow: 'auto' }}>
                    <div className="muted">错误明细（最多显示 20 条）：</div>
                    {importResult.errors.map((err, i) => (
                      <div key={i} style={{ fontSize: 12, color: '#cf1322' }}>
                        {err}
                      </div>
                    ))}
                  </div>
                ) : undefined
              }
            />
          )}
        </Space>
      </Modal>
    </Space>
  )
}
