/**
 * 统一 HTTP 客户端。
 *
 * 约定（与旧前端保持一致）：
 *  - token 存 localStorage.nsbc_token，请求头 Authorization: Bearer <token>
 *  - 401 时清空 token 并跳转 /login（SPA 内部跳转由调用方兜底）
 *  - 后端错误体统一为 { error: string }
 */
export class ApiError extends Error {
  status: number
  constructor(status: number, message: string) {
    super(message)
    this.status = status
  }
}

export const TOKEN_KEY = 'nsbc_token'
export const TENANT_KEY = 'nsbc_tenant'

export function getToken(): string {
  return localStorage.getItem(TOKEN_KEY) || ''
}

export function setToken(token: string) {
  if (token) localStorage.setItem(TOKEN_KEY, token)
  else localStorage.removeItem(TOKEN_KEY)
}

export function getStoredTenant(): string {
  return localStorage.getItem(TENANT_KEY) || ''
}

export function setStoredTenant(tenantId: string) {
  if (tenantId) localStorage.setItem(TENANT_KEY, tenantId)
  else localStorage.removeItem(TENANT_KEY)
}

type Query = Record<string, string | number | boolean | undefined | null>

/** 拼查询串，自动跳过空值 */
export function qs(params: Query): string {
  const sp = new URLSearchParams()
  Object.entries(params).forEach(([k, v]) => {
    if (v === undefined || v === null || v === '') return
    sp.set(k, String(v))
  })
  const s = sp.toString()
  return s ? `?${s}` : ''
}

export async function request<T = unknown>(
  method: string,
  path: string,
  body?: unknown,
  init?: RequestInit,
): Promise<T> {
  const headers: Record<string, string> = { Accept: 'application/json' }
  const token = getToken()
  if (token) headers.Authorization = `Bearer ${token}`
  if (body !== undefined) headers['Content-Type'] = 'application/json'

  const res = await fetch(path, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body),
    ...init,
  })

  if (res.status === 401) {
    setToken('')
    if (!location.pathname.startsWith('/login')) location.replace('/login')
    throw new ApiError(401, '登录已过期，请重新登录')
  }

  const text = await res.text()
  let data: any = null
  if (text) {
    try {
      data = JSON.parse(text)
    } catch {
      data = text
    }
  }
  if (!res.ok) {
    const msg = (data && (data.error || data.message)) || `HTTP ${res.status}`
    throw new ApiError(res.status, typeof msg === 'string' ? msg : JSON.stringify(msg))
  }
  return data as T
}

export const api = {
  get: <T = unknown>(path: string) => request<T>('GET', path),
  post: <T = unknown>(path: string, body?: unknown) => request<T>('POST', path, body),
  put: <T = unknown>(path: string, body?: unknown) => request<T>('PUT', path, body),
  patch: <T = unknown>(path: string, body?: unknown) => request<T>('PATCH', path, body),
  del: <T = unknown>(path: string) => request<T>('DELETE', path),
}

/**
 * 取二进制（录音 wav）。<audio src> 带不了 Authorization 头，
 * 所以统一 fetch 成 Blob 再用 URL.createObjectURL 交给播放器。
 */
export async function getBlob(path: string): Promise<Blob> {
  const headers: Record<string, string> = {}
  const token = getToken()
  if (token) headers.Authorization = `Bearer ${token}`

  const res = await fetch(path, { headers })
  if (res.status === 401) {
    setToken('')
    if (!location.pathname.startsWith('/login')) location.replace('/login')
    throw new ApiError(401, '登录已过期，请重新登录')
  }
  if (!res.ok) throw new ApiError(res.status, `HTTP ${res.status}`)
  return res.blob()
}

/** 租户级通用表 CRUD 基址：/admin/v1/tenants/{tid}/db */
export function dbBase(tenantId: string): string {
  return `/admin/v1/tenants/${encodeURIComponent(tenantId)}/db`
}

/** 租户级业务基址：/admin/v1/tenants/{tid} */
export function tenantBase(tenantId: string): string {
  return `/admin/v1/tenants/${encodeURIComponent(tenantId)}`
}
