// 客户库：跨任务按客户分类 / 关键词 / 任务查询通话结果（同号码取最近一次记录）
import { useCallback, useEffect, useMemo, useState } from 'react'
import { Card, Input, Select, Space, Table, Tabs, Tag, Typography, message } from 'antd'
import type { TableProps } from 'antd'
import { api, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import { CUSTOMER_TAG_OPTIONS, customerTagMeta } from '../lib/customerTags'
import type { CampaignTask, CustomerPage, CustomerRow } from '../lib/types'

interface TaskListResp {
  items?: { task: CampaignTask }[]
  total?: number
}

const STATUS_META: Record<string, { label: string; color: string }> = {
  pending: { label: '待拨', color: 'blue' },
  dialing: { label: '拨打中', color: 'gold' },
  connected: { label: '通话中', color: 'cyan' },
  success: { label: '已接通', color: 'green' },
  done: { label: '已接通', color: 'green' },
  no_answer: { label: '未接听', color: 'orange' },
  failed: { label: '失败', color: 'red' },
  skipped: { label: '频次跳过', color: 'default' },
  dnc: { label: '黑名单', color: 'default' },
  do_not_call: { label: '黑名单', color: 'default' },
}

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

export default function Customers() {
  const tenantId = useTenantId()
  const base = useMemo(() => (tenantId ? `${tenantBase(tenantId)}/campaign` : ''), [tenantId])

  const [tag, setTag] = useState('')
  const [keyword, setKeyword] = useState('')
  const [keywordInput, setKeywordInput] = useState('')
  const [campaignId, setCampaignId] = useState('')
  const [rows, setRows] = useState<CustomerRow[]>([])
  const [total, setTotal] = useState(0)
  const [summary, setSummary] = useState<Record<string, number>>({})
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [tasks, setTasks] = useState<CampaignTask[]>([])

  const load = useCallback(
    async (silent?: boolean) => {
      if (!base) return
      if (!silent) setLoading(true)
      try {
        const r = await api.get<CustomerPage>(
          `${base}/customers${qs({ tag, keyword, campaign_id: campaignId, page, page_size: pageSize })}`,
        )
        setRows(r.items || [])
        setTotal(Number(r.total) || 0)
        setSummary(r.summary || {})
      } catch (e) {
        if (!silent) message.error(`加载客户库失败：${errText(e)}`)
      } finally {
        if (!silent) setLoading(false)
      }
    },
    [base, tag, keyword, campaignId, page, pageSize],
  )

  useEffect(() => {
    void load()
  }, [load])

  useEffect(() => {
    if (!base) return
    api
      .get<TaskListResp>(`${base}/tasks?page=1&page_size=200`)
      .then((r) => setTasks((r.items || []).map((i) => i.task)))
      .catch(() => setTasks([]))
  }, [base])

  const allCount = useMemo(
    () => Object.values(summary).reduce((a, b) => a + Number(b || 0), 0),
    [summary],
  )

  const tabItems = useMemo(
    () => [
      { key: '', label: `全部 ${allCount}` },
      ...CUSTOMER_TAG_OPTIONS.map((o) => ({
        key: o.value,
        label: `${o.label} ${Number(summary[o.value] || 0)}`,
      })),
    ],
    [allCount, summary],
  )

  const columns: TableProps<CustomerRow>['columns'] = [
    {
      title: '号码',
      key: 'phone',
      width: 140,
      render: (_v, r) => <span className="mono" style={{ fontSize: 12 }}>{r.phone}</span>,
    },
    {
      title: '姓名',
      key: 'name',
      width: 100,
      render: (_v, r) => <span style={{ fontSize: 12 }}>{r.name || '-'}</span>,
    },
    {
      title: '客户分类',
      key: 'tag',
      width: 96,
      render: (_v, r) => {
        const meta = customerTagMeta(r.customer_tag)
        if (!meta) return <span style={{ color: '#cbd5e1' }}>-</span>
        return <Tag color={meta.color} style={{ marginInlineEnd: 0 }}>{meta.label}</Tag>
      },
    },
    {
      title: '意向等级',
      key: 'intent',
      width: 84,
      align: 'center',
      render: (_v, r) =>
        r.intent_label ? (
          <Tag color="purple" style={{ marginInlineEnd: 0 }}>{r.intent_label}</Tag>
        ) : (
          <span style={{ color: '#cbd5e1' }}>-</span>
        ),
    },
    {
      title: '状态',
      key: 'status',
      width: 90,
      render: (_v, r) => {
        const m = STATUS_META[r.status] || { label: r.status, color: 'default' }
        return <span style={{ fontSize: 12, color: '#64748b' }}>{m.label}</span>
      },
    },
    {
      title: '通话时长',
      key: 'duration',
      width: 88,
      align: 'center',
      render: (_v, r) => (
        <span className="mono" style={{ fontSize: 11 }}>
          {r.duration_ms > 0 ? `${Math.round(r.duration_ms / 1000)}s` : '-'}
        </span>
      ),
    },
    {
      title: '最近结果',
      key: 'last_result',
      render: (_v, r) => (
        <span style={{ fontSize: 11, color: '#8c8c8c' }}>{r.last_result || '-'}</span>
      ),
    },
    {
      title: '所属任务',
      key: 'campaign',
      width: 160,
      render: (_v, r) => (
        <span style={{ fontSize: 11 }}>{r.campaign_name || r.campaign_id || '-'}</span>
      ),
    },
    {
      title: '最近拨打',
      key: 'last_dial_at',
      width: 140,
      render: (_v, r) => (
        <span className="mono" style={{ fontSize: 11, color: '#8c8c8c' }}>
          {r.last_dial_at ? String(r.last_dial_at).replace('T', ' ').slice(0, 16) : '-'}
        </span>
      ),
    },
  ]

  return (
    <Card
      title={
        <Space size={8}>
          <span>客户库</span>
          <Typography.Text type="secondary" style={{ fontSize: 11, fontWeight: 400 }}>
            按意向分类跨任务查询；明确拒绝的号码会自动进入黑名单
          </Typography.Text>
        </Space>
      }
      styles={{ body: { paddingTop: 8 } }}
    >
      <Tabs
        activeKey={tag}
        size="small"
        items={tabItems}
        onChange={(k) => {
          setTag(k)
          setPage(1)
        }}
        tabBarStyle={{ marginBottom: 8 }}
      />

      <Space wrap style={{ marginBottom: 10 }}>
        <Input.Search
          allowClear
          placeholder="号码 / 姓名"
          style={{ width: 200 }}
          value={keywordInput}
          onChange={(e) => setKeywordInput(e.target.value)}
          onSearch={(v) => {
            setKeyword(v.trim())
            setPage(1)
          }}
        />
        <Select
          allowClear
          style={{ width: 220 }}
          placeholder="按任务筛选"
          value={campaignId || undefined}
          onChange={(v) => {
            setCampaignId(v || '')
            setPage(1)
          }}
          options={tasks.map((t) => ({
            value: t.campaign_id,
            label: t.display_name || t.name || t.campaign_id,
          }))}
        />
      </Space>

      <Table<CustomerRow>
        rowKey={(r) => `${r.phone}-${r.campaign_id}`}
        size="small"
        loading={loading}
        columns={columns}
        dataSource={rows}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 条`,
          onChange: (p, s) => {
            setPage(p)
            setPageSize(s)
          },
        }}
        scroll={{ x: 1000 }}
      />
    </Card>
  )
}
