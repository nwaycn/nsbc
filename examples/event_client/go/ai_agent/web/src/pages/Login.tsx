import { useCallback, useEffect, useState } from 'react'
import { Alert, Button, Card, Form, Input, Typography, message } from 'antd'
import { LockOutlined, ReloadOutlined, UserOutlined } from '@ant-design/icons'
import { useLocation, useNavigate } from 'react-router-dom'
import { useAuth } from '../lib/auth'

/** 拉取一张新验证码（返回 svg 可直接给 <img src=data:...>） */
async function fetchCaptcha(): Promise<{ id: string; svg: string }> {
  const res = await fetch('/admin/v1/auth/captcha', { credentials: 'same-origin' })
  if (!res.ok) throw new Error('captcha_failed')
  const id = res.headers.get('X-Captcha-Id') || ''
  const svg = await res.text()
  return { id, svg }
}

interface LoginFormValues {
  username: string
  password: string
  tenant_id?: string
  captcha: string
}

export default function Login() {
  const { login } = useAuth()
  const navigate = useNavigate()
  const location = useLocation()
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [captchaId, setCaptchaId] = useState('')
  const [captchaSvg, setCaptchaSvg] = useState('')
  const [failCount, setFailCount] = useState(0)
  // 从 URL 取 tenant_id（/t/:tenant_id/login 路径专用）
  const tenantFromUrl = (location.pathname.match(/^\/t\/([^/]+)\/login$/) || [])[1] || ''

  const refreshCaptcha = useCallback(async () => {
    try {
      const { id, svg } = await fetchCaptcha()
      setCaptchaId(id)
      setCaptchaSvg(svg)
    } catch {
      // 拉不到不阻塞登录页（后端若未启用验证码，直接登录即可）
    }
  }, [])

  useEffect(() => {
    refreshCaptcha()
  }, [refreshCaptcha])

  const onFinish = async (v: LoginFormValues) => {
    setLoading(true)
    setErr('')
    try {
      // URL 里有 tenant_id（租户登录）→ 强制用 URL 的；否则用表单填的（平台超管留空）
      const tid = tenantFromUrl || v.tenant_id || ''
      await login(v.username.trim(), v.password, captchaId, v.captcha.trim(), tid)
      message.success(tenantFromUrl ? `租户「${tenantFromUrl}」登录成功` : '登录成功')
      navigate((location.state as { from?: string })?.from || '/', { replace: true })
    } catch (e: any) {
      setErr(e?.message || '登录失败')
      setFailCount((n) => n + 1)
      // 输错超过 3 次自动刷新验证码
      if (failCount >= 2) refreshCaptcha()
    } finally {
      setLoading(false)
    }
  }

  return (
    <div
      style={{
        minHeight: '100vh',
        display: 'grid',
        placeItems: 'center',
        background: 'linear-gradient(135deg,#0f172a 0%,#1e293b 55%,#334155 100%)',
        padding: 16,
      }}
    >
      <Card style={{ width: 400, boxShadow: '0 20px 48px rgba(0,0,0,.35)' }} bordered={false}>
        <div style={{ display: 'flex', alignItems: 'center', gap: 10, marginBottom: 18 }}>
          <div
            style={{
              width: 36,
              height: 36,
              borderRadius: 10,
              background: 'linear-gradient(135deg,#fa8c16,#d4380d)',
              color: '#fff',
              display: 'grid',
              placeItems: 'center',
              fontWeight: 700,
            }}
          >
            N
          </div>
          <div>
            <div style={{ fontWeight: 700, fontSize: 15 }}>NSBC AI 客服</div>
            <div style={{ fontSize: 11, color: '#8c8c8c' }}>运营工作台 · 请登录</div>
          </div>
        </div>

        {err && <Alert type="error" showIcon message={err} style={{ marginBottom: 12 }} />}

        <Form layout="vertical" onFinish={onFinish} requiredMark={false} initialValues={{ username: 'admin' }}>
          {!tenantFromUrl && (
            <Form.Item name="tenant_id" label="租户编码（留空=平台超管）" extra="租户账号请填租户编码，平台超管留空">
              <Input placeholder="例如 acme（可空）" autoComplete="organization" />
            </Form.Item>
          )}
          {tenantFromUrl && (
            <Alert
              type="info"
              showIcon
              message={`正在以租户「${tenantFromUrl}」身份登录`}
              style={{ marginBottom: 12 }}
            />
          )}
          <Form.Item name="username" label="用户名" rules={[{ required: true, message: '请输入用户名' }]}>
            <Input prefix={<UserOutlined />} placeholder={tenantFromUrl ? 'acme_admin' : 'admin'} autoComplete="username" />
          </Form.Item>
          <Form.Item name="password" label="密码" rules={[{ required: true, min: 6, message: '密码至少 6 位' }]}>
            <Input.Password prefix={<LockOutlined />} placeholder="••••••" autoComplete="current-password" />
          </Form.Item>

          {captchaSvg && (
            <Form.Item name="captcha" label="验证码" rules={[{ required: true, message: '请输入算式结果' }]}>
              <Input
                placeholder="例如 7"
                autoComplete="off"
                suffix={
                  <Button
                    type="text"
                    size="small"
                    icon={<ReloadOutlined />}
                    onClick={refreshCaptcha}
                    title="换一张"
                  />
                }
                addonBefore={
                  <span
                    onClick={refreshCaptcha}
                    style={{ cursor: 'pointer', display: 'inline-flex', alignItems: 'center' }}
                    dangerouslySetInnerHTML={{ __html: captchaSvg }}
                  />
                }
              />
            </Form.Item>
          )}

          <Button type="primary" htmlType="submit" block loading={loading} style={{ marginTop: 4 }}>
            登录
          </Button>
        </Form>

        <Typography.Paragraph type="secondary" style={{ fontSize: 11, marginTop: 14, marginBottom: 0 }}>
          连续失败 5 次将锁定 15 分钟；凭据由后端 admin_users 表校验。
        </Typography.Paragraph>
      </Card>
    </div>
  )
}
