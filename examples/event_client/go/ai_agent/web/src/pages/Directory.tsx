/**
 * 分机与座席组 — NSBC 同步目录（只读）
 *
 * 用途：转人工目标的候选来源。NSBC 控制台的「分机管理」与「分机队列（座席组）」
 * 通过 /ext/v1/extensions、/ext/v1/queues 同步到本系统，这里只做展示、手动同步
 * 与存量脏目标体检；增删改仍然在 NSBC 控制台完成。
 */
import { useCallback, useEffect, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Descriptions,
  Empty,
  Input,
  Space,
  Statistic,
  Switch,
  Table,
  Tabs,
  Tag,
  Tooltip,
  Typography,
} from 'antd'
import { ReloadOutlined } from '@ant-design/icons'
import { api, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

const { Text } = Typography

interface ExtRow {
  extension: string
  realm: string
  enabled: boolean
  ext_type: string
  clip: string
  description: string
  synced_at?: string
}

interface MemberRow {
  extension: string
  weight: number
  enabled: boolean
}

interface GroupRow {
  name: string
  enabled: boolean
  ring_strategy: string
  max_wait_sec: number
  wrap_time_s: number
  require_skill: string
  overflow: string
  description: string
  members: MemberRow[]
  synced_at?: string
}

interface SyncStatus {
  synced_at: string
  ext_count: number
  group_count: number
  last_error: string
}

interface InvalidRow {
  template_id: number
  template_name: string
  node_key: string
  node_name: string
  action_type: string
  dest_kind: string
  dest: string
  reason: string
}

function errText(e: unknown): string {
  if (e instanceof Error) return e.message
  if (typeof e === 'string') return e
  return '未知错误'
}

/** 只保留日期时间到分钟，避免表格里时间戳过长 */
function fmtTime(s?: string): string {
  if (!s) return '—'
  const d = new Date(s)
  if (Number.isNaN(d.getTime())) return s
  return d.toLocaleString('zh-CN', { hour12: false })
}

export default function Directory() {
  const { message } = App.useApp()
  const tid = useTenantId()
  const base = tid ? `${tenantBase(tid)}/directory` : ''

  const [loading, setLoading] = useState(false)
  const [syncing, setSyncing] = useState(false)
  const [exts, setExts] = useState<ExtRow[]>([])
  const [groups, setGroups] = useState<GroupRow[]>([])
  const [status, setStatus] = useState<SyncStatus | null>(null)
  const [invalid, setInvalid] = useState<InvalidRow[]>([])
  const [keyword, setKeyword] = useState('')
  const [enabledOnly, setEnabledOnly] = useState(false)

  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    try {
      const q = qs({ keyword, enabled: enabledOnly ? 'true' : '' })
      const [e, g, st, iv] = await Promise.all([
        api.get<{ items: ExtRow[] }>(`${base}/extensions${q}`),
        api.get<{ items: GroupRow[] }>(`${base}/agent-groups${q}`),
        api.get<{ status: SyncStatus | null }>(`${base}/status`),
        api.get<{ items: InvalidRow[] }>(`${base}/validate`),
      ])
      setExts(e.items || [])
      setGroups(g.items || [])
      setStatus(st.status || null)
      setInvalid(iv.items || [])
    } catch (err) {
      message.error(`加载目录失败：${errText(err)}`)
    } finally {
      setLoading(false)
    }
  }, [base, keyword, enabledOnly, message])

  useEffect(() => {
    void load()
  }, [load])

  const doSync = async () => {
    if (!base) return
    setSyncing(true)
    try {
      const r = await api.post<{ result: { extensions: number; groups: number } }>(`${base}/sync`)
      message.success(`同步完成：分机 ${r.result?.extensions ?? 0} 个，座席组 ${r.result?.groups ?? 0} 个`)
      await load()
    } catch (err) {
      message.error(`同步失败：${errText(err)}`)
    } finally {
      setSyncing(false)
    }
  }

  return (
    <div style={{ padding: 16 }}>
      <Card
        title="分机与座席组（来自 NSBC）"
        extra={
          <Space>
            <Input.Search
              allowClear
              placeholder="搜索分机号 / 组名 / 备注"
              style={{ width: 220 }}
              onSearch={(v) => setKeyword(v)}
            />
            <Tooltip title="只看启用中的条目">
              <Space size={4}>
                <Switch size="small" checked={enabledOnly} onChange={setEnabledOnly} />
                <Text type="secondary" style={{ fontSize: 12 }}>
                  仅启用
                </Text>
              </Space>
            </Tooltip>
            <Button icon={<ReloadOutlined />} loading={syncing} onClick={doSync}>
              立即同步
            </Button>
          </Space>
        }
      >
        <Descriptions size="small" column={4} style={{ marginBottom: 8 }}>
          <Descriptions.Item label="分机">
            {status ? <Statistic value={status.ext_count} valueStyle={{ fontSize: 16 }} /> : '—'}
          </Descriptions.Item>
          <Descriptions.Item label="座席组">
            {status ? <Statistic value={status.group_count} valueStyle={{ fontSize: 16 }} /> : '—'}
          </Descriptions.Item>
          <Descriptions.Item label="最近同步">{fmtTime(status?.synced_at)}</Descriptions.Item>
          <Descriptions.Item label="状态">
            {status?.last_error ? <Tag color="red">同步失败</Tag> : <Tag color="green">正常</Tag>}
          </Descriptions.Item>
        </Descriptions>
        {status?.last_error ? (
          <Alert type="error" showIcon style={{ marginBottom: 8 }} message={status.last_error} />
        ) : (
          <Alert
            type="info"
            showIcon
            style={{ marginBottom: 8 }}
            message="数据每 5 分钟自动同步一次；转人工节点里的「分机 / 座席组」下拉候选来自这里。"
            description="座席组成员必须是 NSBC 中已注册的内部分机，否则运行期转接会因「无可用座席」失败。"
          />
        )}

        <Tabs
          items={[
            {
              key: 'groups',
              label: `座席组（${groups.length}）`,
              children: (
                <Table<GroupRow>
                  rowKey="name"
                  size="small"
                  loading={loading}
                  dataSource={groups}
                  pagination={{ pageSize: 20, hideOnSinglePage: true }}
                  locale={{ emptyText: <Empty description="暂无座席组，请先在 NSBC 控制台创建分机队列后点「立即同步」" /> }}
                  expandable={{
                    expandedRowRender: (r) => (
                      <Space wrap size={[8, 8]}>
                        {r.members.length === 0 ? (
                          <Text type="secondary">暂无成员</Text>
                        ) : (
                          r.members.map((m) => (
                            <Tag key={m.extension} color={m.enabled ? 'blue' : 'default'}>
                              {m.extension}
                              {m.weight ? ` · w${m.weight}` : ''}
                              {m.enabled ? '' : '（停用）'}
                            </Tag>
                          ))
                        )}
                      </Space>
                    ),
                  }}
                  columns={[
                    { title: '组名', dataIndex: 'name', width: 180 },
                    {
                      title: '成员数',
                      width: 90,
                      render: (_, r) => r.members.filter((m) => m.enabled).length,
                    },
                    { title: '振铃策略', dataIndex: 'ring_strategy', width: 120 },
                    {
                      title: '技能要求',
                      dataIndex: 'require_skill',
                      width: 140,
                      render: (v: string) => v || <Text type="secondary">不限</Text>,
                    },
                    {
                      title: '溢出目标',
                      dataIndex: 'overflow',
                      width: 140,
                      render: (v: string) => v || <Text type="secondary">—</Text>,
                    },
                    { title: '备注', dataIndex: 'description' },
                    {
                      title: '状态',
                      dataIndex: 'enabled',
                      width: 80,
                      render: (v: boolean) => (v ? <Tag color="green">启用</Tag> : <Tag>停用</Tag>),
                    },
                    { title: '同步时间', dataIndex: 'synced_at', width: 170, render: fmtTime },
                  ]}
                />
              ),
            },
            {
              key: 'exts',
              label: `分机（${exts.length}）`,
              children: (
                <Table<ExtRow>
                  rowKey={(r) => `${r.realm}/${r.extension}`}
                  size="small"
                  loading={loading}
                  dataSource={exts}
                  pagination={{ pageSize: 20, hideOnSinglePage: true }}
                  locale={{ emptyText: <Empty description="暂无分机，请先在 NSBC 控制台创建分机后点「立即同步」" /> }}
                  columns={[
                    { title: '分机号', dataIndex: 'extension', width: 140 },
                    { title: '域', dataIndex: 'realm', width: 180 },
                    {
                      title: '类型',
                      dataIndex: 'ext_type',
                      width: 110,
                      render: (v: string) =>
                        v === 'external' ? <Tag color="orange">外部分机</Tag> : <Tag>内部分机</Tag>,
                    },
                    { title: '备注', dataIndex: 'description' },
                    {
                      title: '状态',
                      dataIndex: 'enabled',
                      width: 80,
                      render: (v: boolean) => (v ? <Tag color="green">启用</Tag> : <Tag>停用</Tag>),
                    },
                    {
                      title: '可用作转人目标',
                      width: 130,
                      render: (_, r) =>
                        r.ext_type === 'external' ? (
                          <Tooltip title="外部分机靠中继外呼，AI 转接时无法用 sip:<ext>@<realm> 表达，C 侧会直接跳过">
                            <Tag color="red">否</Tag>
                          </Tooltip>
                        ) : (
                          <Tag color="green">是</Tag>
                        ),
                    },
                    { title: '同步时间', dataIndex: 'synced_at', width: 170, render: fmtTime },
                  ]}
                />
              ),
            },
            {
              key: 'invalid',
              label: `脏目标体检（${invalid.length}）`,
              children: (
                <>
                  <Alert
                    type={invalid.length ? 'warning' : 'success'}
                    showIcon
                    style={{ marginBottom: 8 }}
                    message={
                      invalid.length
                        ? '以下节点的转人工目标在 NSBC 目录中不存在，运行期会转接失败并播兜底话术'
                        : '所有转人工目标都能在 NSBC 目录中找到'
                    }
                  />
                  <Table<InvalidRow>
                    rowKey={(r) => `${r.template_id}/${r.node_key}`}
                    size="small"
                    loading={loading}
                    dataSource={invalid}
                    pagination={{ pageSize: 20, hideOnSinglePage: true }}
                    columns={[
                      { title: '话术模板', dataIndex: 'template_name', width: 180 },
                      { title: '节点', width: 160, render: (_, r) => `${r.node_key}（${r.node_name}）` },
                      { title: '动作', dataIndex: 'action_type', width: 110 },
                      {
                        title: '配置目标',
                        width: 220,
                        render: (_, r) => `${r.dest_kind || 'auto'} → ${r.dest}`,
                      },
                      { title: '问题', dataIndex: 'reason' },
                    ]}
                  />
                </>
              ),
            },
          ]}
        />
      </Card>
    </div>
  )
}
