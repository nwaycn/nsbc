import { App as AntApp, ConfigProvider, Spin } from 'antd'
import zhCN from 'antd/locale/zh_CN'
import dayjs from 'dayjs'
import 'dayjs/locale/zh-cn'
import { BrowserRouter, Navigate, Route, Routes, useLocation } from 'react-router-dom'
import AppLayout from './layout/AppLayout'
import { AuthProvider, useAuth } from './lib/auth'
import Login from './pages/Login'
import Workbench from './pages/Workbench'
import Scenes from './pages/Scenes'
import BizTypes from './pages/BizTypes'
import Skills from './pages/Skills'
import Knowledge from './pages/Knowledge'
import Contacts from './pages/Contacts'
import Customers from './pages/Customers'
import Lines from './pages/Lines'
import LineGroups from './pages/LineGroups'
import NumberGroups from './pages/NumberGroups'
import RouteList from './pages/RouteList'
import Directory from './pages/Directory'
import CallRecords from './pages/CallRecords'
import CampaignMonitor from './pages/CampaignMonitor'
import FlowEditor from './pages/FlowEditor'
import LlmProfiles from './pages/LlmProfiles'
import VarEndpoints from './pages/VarEndpoints'
import Observe from './pages/Observe'
import Safety from './pages/Safety'
import Tenants from './pages/Tenants'
import Users from './pages/Users'

dayjs.locale('zh-cn')

/** 登录守卫：无会话时跳 /login，会话恢复中显示加载态 */
function Protected() {
  const { me, booting } = useAuth()
  const location = useLocation()

  if (booting) {
    return (
      <div style={{ minHeight: '100vh', display: 'grid', placeItems: 'center' }}>
        <Spin size="large" tip="正在恢复会话…">
          <div style={{ padding: 48 }} />
        </Spin>
      </div>
    )
  }
  if (!me) return <Navigate to="/login" replace state={{ from: location.pathname }} />
  return <AppLayout />
}

export default function App() {
  return (
    <ConfigProvider
      locale={zhCN}
      theme={{
        token: {
          colorPrimary: '#1677ff',
          borderRadius: 6,
          fontSize: 13,
        },
      }}
    >
      <AntApp>
        <BrowserRouter>
          <AuthProvider>
            <Routes>
              <Route path="/login" element={<Login />} />
              <Route path="/t/:tenant_id/login" element={<Login />} />
              <Route element={<Protected />}>
                <Route path="/" element={<Workbench />} />
                <Route path="/scenes" element={<Scenes />} />
                <Route path="/biz-types" element={<BizTypes />} />
                <Route path="/skills" element={<Skills />} />
                <Route path="/knowledge" element={<Knowledge />} />
                <Route path="/contacts" element={<Contacts />} />
                <Route path="/customers" element={<Customers />} />
                <Route path="/lines" element={<Lines />} />
                <Route path="/line-groups" element={<LineGroups />} />
                <Route path="/number-groups" element={<NumberGroups />} />
                <Route path="/routes" element={<RouteList />} />
                <Route path="/directory" element={<Directory />} />
                {/* 呼叫任务与任务监控已合并为同一页（4 步向导 + 任务列表），旧路径保留跳转 */}
                <Route path="/call-tasks" element={<Navigate to="/campaign-monitor" replace />} />
                <Route path="/call-records" element={<CallRecords />} />
                <Route path="/campaign-monitor" element={<CampaignMonitor />} />
                <Route path="/flow-editor" element={<FlowEditor />} />
                <Route path="/llm-profiles" element={<LlmProfiles />} />
                <Route path="/var-endpoints" element={<VarEndpoints />} />
                <Route path="/observe" element={<Observe />} />
                <Route path="/safety" element={<Safety />} />
                <Route path="/tenants" element={<Tenants />} />
                <Route path="/users" element={<Users />} />
                <Route path="*" element={<Navigate to="/" replace />} />
              </Route>
            </Routes>
          </AuthProvider>
        </BrowserRouter>
      </AntApp>
    </ConfigProvider>
  )
}
