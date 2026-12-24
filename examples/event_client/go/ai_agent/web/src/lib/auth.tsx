import { createContext, useCallback, useContext, useEffect, useMemo, useState, type ReactNode } from 'react'
import { api, getStoredTenant, getToken, setStoredTenant, setToken } from '../lib/api'
import type { LoginResult, MeInfo } from '../lib/types'

interface AuthState {
  me: MeInfo | null
  /** 当前生效租户（super_admin 可切换；tenant_admin 登录时锁定） */
  tenantId: string
  booting: boolean
  login: (username: string, password: string, captchaId?: string, captcha?: string, tenantId?: string) => Promise<LoginResult>
  logout: () => Promise<void>
  switchTenant: (tenantId: string) => void
}

const AuthContext = createContext<AuthState | null>(null)

export function AuthProvider({ children }: { children: ReactNode }) {
  const [me, setMe] = useState<MeInfo | null>(null)
  const [tenantId, setTenantId] = useState<string>(getStoredTenant())
  const [booting, setBooting] = useState<boolean>(!!getToken())

  // 有 token 时校验一次，作为刷新页面后的会话恢复
  useEffect(() => {
    let alive = true
    if (!getToken()) {
      setBooting(false)
      return
    }
    api
      .get<MeInfo>('/admin/v1/auth/me')
      .then((info) => {
        if (!alive) return
        setMe(info)
        if (!getStoredTenant() && info.tenant_id) {
          setStoredTenant(info.tenant_id)
          setTenantId(info.tenant_id)
        }
      })
      .catch(() => {
        if (alive) setToken('')
      })
      .finally(() => {
        if (alive) setBooting(false)
      })
    return () => {
      alive = false
    }
  }, [])

  const login = useCallback(async (username: string, password: string, captchaId?: string, captcha?: string, tenantId?: string) => {
    const res = await api.post<LoginResult>('/admin/v1/auth/login', {
      username,
      password,
      tenant_id: tenantId || '',
      captcha_id: captchaId || '',
      captcha: captcha || '',
    })
    setToken(res.access_token)
    // 租户账号登录时，强制锁定为该租户（不可切换）
    const effectiveTid = res.tenant_id || tenantId || ''
    setStoredTenant(effectiveTid)
    setTenantId(effectiveTid)
    const info = await api.get<MeInfo>('/admin/v1/auth/me')
    setMe(info)
    return res
  }, [])

  const logout = useCallback(async () => {
    try {
      await api.post('/admin/v1/auth/logout')
    } catch {
      // 登出失败（token 已失效等）不阻塞前端清理
    }
    setToken('')
    setMe(null)
  }, [])

  const switchTenant = useCallback((next: string) => {
    setStoredTenant(next)
    setTenantId(next)
  }, [])

  const value = useMemo(
    () => ({ me, tenantId, booting, login, logout, switchTenant }),
    [me, tenantId, booting, login, logout, switchTenant],
  )

  return <AuthContext.Provider value={value}>{children}</AuthContext.Provider>
}

export function useAuth(): AuthState {
  const ctx = useContext(AuthContext)
  if (!ctx) throw new Error('useAuth 必须在 AuthProvider 内使用')
  return ctx
}

/** 页面里取租户 ID 的便捷 hook（保证非空，否则由路由守卫兜底） */
export function useTenantId(): string {
  const { tenantId, me } = useAuth()
  return tenantId || me?.tenant_id || ''
}
