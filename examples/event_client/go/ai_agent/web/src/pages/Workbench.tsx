import { useEffect, useState } from 'react'
import { Alert, Card, Col, Descriptions, Empty, Row, Space, Statistic, Tag, Typography } from 'antd'
import {
  ApiOutlined,
  BarChartOutlined,
  DeploymentUnitOutlined,
  NodeIndexOutlined,
  PhoneOutlined,
  TeamOutlined,
} from '@ant-design/icons'
import { Link } from 'react-router-dom'
import { api, dbBase } from '../lib/api'
import { useAuth, useTenantId } from '../lib/auth'
import type { PageResult, TableMeta } from '../lib/types'

interface CountState {
  scenarios: number
  skills: number
  campaigns: number
  contacts: number
  knowledge: number
  lineGroups: number
  routeRules: number
  templates: number
}

const ZERO: CountState = {
  scenarios: 0,
  skills: 0,
  campaigns: 0,
  contacts: 0,
  knowledge: 0,
  lineGroups: 0,
  routeRules: 0,
  templates: 0,
}

const SHORTCUTS = [
  { to: '/campaign-monitor', title: '任务监控', desc: '建任务、导入号码、实时查看外呼进度', icon: <BarChartOutlined /> },
  { to: '/flow-editor', title: '话术编排', desc: '节点画布、YAML 导入导出、对话模拟', icon: <DeploymentUnitOutlined /> },
  { to: '/number-groups', title: '号码管理', desc: '号码组导入、DNC 黑名单、批量操作', icon: <TeamOutlined /> },
  { to: '/routes', title: '呼入路由', desc: '路由规则命中并自动同步 NSBC dialplan', icon: <NodeIndexOutlined /> },
  { to: '/lines', title: '线路中心', desc: '中继与线路组、NSBC 可用中继探测', icon: <ApiOutlined /> },
  { to: '/observe', title: '对话观察', desc: 'SSE 实时对话流与质检', icon: <PhoneOutlined /> },
]

export default function Workbench() {
  const { me } = useAuth()
  const tenantId = useTenantId()
  const [counts, setCounts] = useState<CountState>(ZERO)
  const [tables, setTables] = useState<TableMeta[]>([])
  const [err, setErr] = useState('')

  useEffect(() => {
    if (!tenantId) return
    const base = dbBase(tenantId)
    const one = (path: string) =>
      api
        .get<PageResult<any>>(`${base}/${path}${path.includes('?') ? '&' : '?'}page=1&page_size=1`)
        .then((r) => r.total || 0)
        .catch(() => 0)

    Promise.all([
      one('scenarios'),
      one('skills'),
      one('campaigns'),
      one('contacts'),
      one('knowledge-bases'),
      one('line-groups'),
      api
        .get<PageResult<any>>(`/admin/v1/tenants/${encodeURIComponent(tenantId)}/route/rules`)
        .then((r) => r.total || (r.items || []).length)
        .catch(() => 0),
      api
        .get<PageResult<any>>(`/admin/v1/tenants/${encodeURIComponent(tenantId)}/flow/templates?page=1&page_size=1`)
        .then((r) => r.total || 0)
        .catch(() => 0),
    ]).then(([scenarios, skills, campaigns, contacts, knowledge, lineGroups, routeRules, templates]) => {
      setCounts({ scenarios, skills, campaigns, contacts, knowledge, lineGroups, routeRules, templates })
    })

    api
      .get<{ tables: TableMeta[] }>('/admin/v1/db/schema')
      .then((r) => setTables(r.tables || []))
      .catch((e) => setErr(e.message))
  }, [tenantId])

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {err && <Alert type="error" showIcon message={`读取数据库元信息失败：${err}`} />}

      <Card size="small" bordered={false}>
        <Row gutter={12}>
          <Col xs={12} md={6}>
            <Statistic title="场景" value={counts.scenarios} suffix="个" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="技能" value={counts.skills} suffix="条" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="话术模板" value={counts.templates} suffix="个" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="呼叫任务" value={counts.campaigns} suffix="个" />
          </Col>
        </Row>
        <Row gutter={12} style={{ marginTop: 12 }}>
          <Col xs={12} md={6}>
            <Statistic title="联系人" value={counts.contacts} suffix="人" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="知识库" value={counts.knowledge} suffix="个" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="线路组" value={counts.lineGroups} suffix="个" />
          </Col>
          <Col xs={12} md={6}>
            <Statistic title="呼入路由" value={counts.routeRules} suffix="条" />
          </Col>
        </Row>
      </Card>

      <Row gutter={[12, 12]}>
        {SHORTCUTS.map((s) => (
          <Col xs={24} md={12} xl={8} key={s.to}>
            <Link to={s.to}>
              <Card size="small" hoverable>
                <Space align="start" size={10}>
                  <div style={{ fontSize: 18, color: '#1677ff' }}>{s.icon}</div>
                  <div>
                    <div style={{ fontWeight: 600 }}>{s.title}</div>
                    <div className="muted">{s.desc}</div>
                  </div>
                </Space>
              </Card>
            </Link>
          </Col>
        ))}
      </Row>

      <Card size="small" title="当前会话" bordered={false}>
        <Descriptions size="small" column={2}>
          <Descriptions.Item label="用户">{me?.username}</Descriptions.Item>
          <Descriptions.Item label="角色">
            <Tag color={me?.role === 'super_admin' ? 'gold' : 'blue'}>{me?.role}</Tag>
          </Descriptions.Item>
          <Descriptions.Item label="租户">{tenantId || '-'}</Descriptions.Item>
          <Descriptions.Item label="数据库表">{tables.length ? `${tables.length} 张` : '读取中…'}</Descriptions.Item>
        </Descriptions>
      </Card>

      {!tables.length && !err && <Empty description="正在读取表元数据…" />}

      <Typography.Text type="secondary" style={{ fontSize: 11 }}>
        React + Ant Design 版本：所有页面共用同一套登录态与租户上下文，接口与旧版一致。
      </Typography.Text>
    </Space>
  )
}
