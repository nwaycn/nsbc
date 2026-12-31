import { useMemo, useState } from 'react'
import { Avatar, Dropdown, Layout, Menu, Select, Space, Tag, Typography, message } from 'antd'
import {
  ApiOutlined,
  AppstoreAddOutlined,
  AppstoreOutlined,
  AudioOutlined,
  ClusterOutlined,
  CustomerServiceOutlined,
  DashboardOutlined,
  DeploymentUnitOutlined,
  LogoutOutlined,
  NodeIndexOutlined,
  PhoneOutlined,
  ProfileOutlined,
  SafetyOutlined,
  SolutionOutlined,
  TeamOutlined,
  WalletOutlined,
} from '@ant-design/icons'
import { Link, Outlet, useLocation, useNavigate } from 'react-router-dom'
import { useAuth } from '../lib/auth'
import { api } from '../lib/api'
import type { PageResult, TenantRow } from '../lib/types'
import { useEffect } from 'react'

const { Header, Sider, Content } = Layout

/** 角色最低可见级别 */
type MinRole = 'super_admin' | 'tenant_admin' | 'operator' | 'viewer'

interface NavItem {
  key: string
  label: string
  icon: React.ReactNode
  /** 仅 super_admin 可见 */
  adminOnly?: boolean
  /** 该角色最低可见级别 */
  minRole?: MinRole
}

/** 角色权限层级数字（越大权限越高） */
const ROLE_LEVEL: Record<string, number> = {
  super_admin: 4,
  tenant_admin: 3,
  admin: 3,
  operator: 2,
  agent: 1,
  viewer: 1,
}

const MIN_ROLE_LEVEL: Record<MinRole, number> = {
  super_admin: 4,
  tenant_admin: 3,
  operator: 2,
  viewer: 1,
}

const NAV_GROUPS: { title: string; items: NavItem[] }[] = [
  {
    title: '运营',
    items: [
      { key: '/', label: '工作台', icon: <DashboardOutlined />, minRole: 'viewer' },
      // 话术技能 / 知识库随场景走：入口在「场景管理」每行的技能/知识库按钮，不再单独占菜单
      { key: '/scenes', label: '场景管理', icon: <AppstoreOutlined />, minRole: 'operator' },
      { key: '/biz-types', label: '业务类型管理', icon: <AppstoreAddOutlined />, minRole: 'operator' },
      { key: '/contacts', label: '联系人', icon: <TeamOutlined />, minRole: 'operator' },
      { key: '/customers', label: '客户库', icon: <SolutionOutlined />, minRole: 'operator' },
      { key: '/tenants', label: '租户管理', icon: <WalletOutlined />, adminOnly: true },
      { key: '/users', label: '用户管理', icon: <TeamOutlined />, minRole: 'tenant_admin' },
    ],
  },
  {
    title: '路由与外呼',
    items: [
      { key: '/lines', label: '线路中心', icon: <ApiOutlined />, minRole: 'tenant_admin' },
      { key: '/line-groups', label: '线路组', icon: <ClusterOutlined />, minRole: 'tenant_admin' },
      { key: '/number-groups', label: '号码管理', icon: <ProfileOutlined />, minRole: 'operator' },
      { key: '/routes', label: '呼入路由', icon: <NodeIndexOutlined />, minRole: 'tenant_admin' },
      // 分机与座席组：NSBC 同步目录，转人工节点的候选来源
      { key: '/directory', label: '分机与座席组', icon: <TeamOutlined />, minRole: 'tenant_admin' },
      // 呼叫任务 = 任务监控（同一页：4 步向导 + 任务列表 + 号码池），不再拆成两个入口
      { key: '/campaign-monitor', label: '呼叫任务', icon: <PhoneOutlined />, minRole: 'operator' },
      { key: '/call-records', label: '通话记录', icon: <CustomerServiceOutlined />, minRole: 'viewer' },
    ],
  },
  {
    title: '编排与质量',
    items: [
      { key: '/flow-editor', label: '话术编排', icon: <DeploymentUnitOutlined />, minRole: 'operator' },
      // AI 话术生成器的模型配置（租户级基础配置，不单独占「AI 生成器」一级菜单）
      { key: '/llm-profiles', label: '模型配置', icon: <ApiOutlined />, minRole: 'tenant_admin' },
      // 节点级取数的外部业务接口（AI话术变量改造.md §7.1）
      { key: '/var-endpoints', label: '业务接口', icon: <NodeIndexOutlined />, minRole: 'tenant_admin' },
      { key: '/observe', label: '对话观察', icon: <AudioOutlined />, minRole: 'viewer' },
      { key: '/safety', label: '质量监控', icon: <SafetyOutlined />, minRole: 'tenant_admin' },
    ],
  },
]

/** 判断当前用户能否看到某菜单项 */
function canSee(item: NavItem, role: string | undefined, isSuperAdmin: boolean): boolean {
  if (item.adminOnly && !isSuperAdmin) return false
  if (!item.minRole) return true
  const userLevel = ROLE_LEVEL[role || 'viewer'] ?? 1
  const needLevel = MIN_ROLE_LEVEL[item.minRole]
  return userLevel >= needLevel
}

export default function AppLayout() {
  const { me, tenantId, logout, switchTenant } = useAuth()
  const location = useLocation()
  const navigate = useNavigate()
  const [tenants, setTenants] = useState<TenantRow[]>([])
  const [collapsed, setCollapsed] = useState(false)

  const isSuperAdmin = me?.role === 'super_admin'
  const userRole = me?.role || 'viewer'

  // super_admin 才允许跨租户切换：从全局表 /admin/v1/db/tenants 拉列表
  useEffect(() => {
    if (!isSuperAdmin) return
    api
      .get<PageResult<TenantRow>>('/admin/v1/db/tenants?page=1&page_size=200')
      .then((r) => setTenants(r.items || []))
      .catch(() => setTenants([]))
  }, [isSuperAdmin])

  const selectedKey = useMemo(() => {
    const path = location.pathname
    if (path === '/') return '/'
    const all = NAV_GROUPS.flatMap((g) => g.items.map((i) => i.key))
    const hit = all.filter((k) => k !== '/' && path.startsWith(k)).sort((a, b) => b.length - a.length)[0]
    return hit || path
  }, [location.pathname])

  const menuItems = NAV_GROUPS.map((g) => ({
    type: 'group' as const,
    label: g.title,
    children: g.items
      .filter((i) => canSee(i, userRole, isSuperAdmin))
      .map((i) => ({
        key: i.key,
        icon: i.icon,
        label: <Link to={i.key}>{i.label}</Link>,
      })),
  })).filter((g) => g.children.length > 0)

  const onLogout = async () => {
    await logout()
    message.success('已退出登录')
    navigate('/login', { replace: true })
  }

  return (
    <Layout style={{ minHeight: '100vh' }}>
      <Sider
        theme="light"
        collapsible
        collapsed={collapsed}
        onCollapse={setCollapsed}
        width={216}
        style={{ borderRight: '1px solid #f0f0f0' }}
      >
        <div
          style={{
            height: 56,
            display: 'flex',
            alignItems: 'center',
            gap: 8,
            padding: collapsed ? '0 16px' : '0 18px',
            borderBottom: '1px solid #f0f0f0',
          }}
        >
          <div
            style={{
              width: 28,
              height: 28,
              borderRadius: 8,
              background: 'linear-gradient(135deg,#fa8c16,#d4380d)',
              color: '#fff',
              display: 'grid',
              placeItems: 'center',
              fontWeight: 700,
              fontSize: 13,
              flex: '0 0 auto',
            }}
          >
            N
          </div>
          {!collapsed && (
            <div style={{ lineHeight: 1.15, overflow: 'hidden' }}>
              <div style={{ fontWeight: 700, fontSize: 13, whiteSpace: 'nowrap' }}>NSBC AI 客服</div>
              <div style={{ fontSize: 10, color: '#8c8c8c', whiteSpace: 'nowrap' }}>运营工作台</div>
            </div>
          )}
        </div>
        <Menu mode="inline" selectedKeys={[selectedKey]} items={menuItems} style={{ borderInlineEnd: 'none' }} />
      </Sider>
      <Layout>
        <Header
          style={{
            background: '#fff',
            borderBottom: '1px solid #f0f0f0',
            padding: '0 20px',
            height: 56,
            display: 'flex',
            alignItems: 'center',
            gap: 12,
          }}
        >
          <Typography.Text strong style={{ fontSize: 14 }}>
            {NAV_GROUPS.flatMap((g) => g.items).find((i) => i.key === selectedKey)?.label || '工作台'}
          </Typography.Text>
          <div style={{ flex: 1 }} />
          {isSuperAdmin ? (
            <Space size={6}>
              <span style={{ fontSize: 12, color: '#8c8c8c' }}>租户</span>
              <Select
                size="small"
                style={{ width: 168 }}
                value={tenantId || undefined}
                onChange={switchTenant}
                options={tenants.map((t) => ({ value: t.tenant_id, label: t.display_name || t.name || t.tenant_id }))}
                placeholder="选择租户"
              />
            </Space>
          ) : (
            <Tag color="blue">{tenantId || 'default'}</Tag>
          )}
          <Dropdown
            menu={{
              items: [{ key: 'logout', icon: <LogoutOutlined />, label: '退出登录', onClick: onLogout }],
            }}
          >
            <Space size={6} style={{ cursor: 'pointer' }}>
              <Avatar size={26} style={{ background: '#1677ff' }}>
                {(me?.username || 'A').slice(0, 1).toUpperCase()}
              </Avatar>
              <span style={{ fontSize: 12 }}>
                {me?.username || 'admin'}
                <span style={{ color: '#8c8c8c' }}> ({me?.role || '-'})</span>
              </span>
            </Space>
          </Dropdown>
        </Header>
        <Content style={{ padding: 16, background: '#f5f7fa' }}>
          <Outlet />
        </Content>
      </Layout>
    </Layout>
  )
}
