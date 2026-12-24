import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  AutoComplete,
  Button,
  Card,
  Col,
  Descriptions,
  Empty,
  Form,
  Input,
  InputNumber,
  Modal,
  Popconfirm,
  Row,
  Select,
  Space,
  Switch,
  Table,
  Tag,
  Typography,
} from 'antd'
import type { TableColumnsType } from 'antd'
import {
  DeleteOutlined,
  EditOutlined,
  PlusOutlined,
  ReloadOutlined,
  SaveOutlined,
  SearchOutlined,
} from '@ant-design/icons'
import { Link } from 'react-router-dom'
import { api, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

// =============================================================================
// 线路中心
//
// 本页聚合「租户 YAML 侧线路配置」，全部来自 internal/admin 的租户级路由：
//   GET  /line-config                       完整租户配置（概览）
//   GET  /line-groups                       YAML 线路组（map 或列表）
//   PUT  /line-groups/{group_name}          覆盖保存单个 YAML 线路组
//   GET  /carrier-routes                    运营商号段路由
//   PUT  /carrier-routes                    全量覆盖保存运营商路由
//   GET  /line-status                       线路状态（后端仍是占位实现）
//   GET  /line/available-trunks             NSBC /ext/v1/trunks 实时中继
//
// 注意：后端结构体 tenant.LineGroupConfig / CarrierRoute 只有 yaml tag、没有
// json tag，因此 JSON 键是 Go 字段名（如 RouteGroupName）。这里读取时做多键名
// 容错，写入时统一用 Go 字段名，避免因序列化差异白屏。
// =============================================================================

/** 后端返回的任意对象 */
type Obj = Record<string, unknown>

/** YAML 线路组里的一个中继绑定（tenant.TrunkBinding） */
interface TrunkBindingRow {
  trunkName: string
  desiredShare?: number
  maxConcurrent?: number
}

/** 一个 YAML 线路组（tenant.LineGroupConfig，键为线路组名） */
interface YamlGroupRow {
  groupName: string
  routeGroupName: string
  concurrentLimit?: number
  trunks: TrunkBindingRow[]
}

/** 运营商路由（tenant.CarrierRoute） */
interface CarrierRouteRow {
  name: string
  pattern: string
  lineGroup: string
}

/** 线路配置概览（GET /line-config 中与线路相关的部分） */
interface LineOverview {
  tenantId: string
  tenantName: string
  maxConcurrent?: number
  scenarioCount: number
  groups: YamlGroupRow[]
  carrierRoutes: CarrierRouteRow[]
}

/** NSBC 中继（GET /line/available-trunks 的 items） */
interface AvailableTrunk {
  id?: number
  name: string
  gatewayName?: string
  profileName?: string
  kind?: string
  host?: string
  port?: number
  maxChannels?: number
  weight?: number
  priority?: number
  enabled?: boolean
}

/** 概览里的中继绑定扁平行 */
interface TrunkBindingFlat {
  key: string
  groupName: string
  trunkName: string
  desiredShare?: number
  maxConcurrent?: number
}

/** YAML 线路组编辑表单 */
interface YamlTrunkForm {
  trunk_name?: string
  desired_share?: number
  max_concurrent?: number
}

interface YamlGroupFormValues {
  route_group_name?: string
  concurrent_limit?: number
  trunks?: YamlTrunkForm[]
}

// =============================================================================
// 取值工具：后端 JSON 键名可能是 Go 字段名或 yaml 风格，统一容错读取
// =============================================================================

function asObj(v: unknown): Obj {
  return v !== null && typeof v === 'object' && !Array.isArray(v) ? (v as Obj) : {}
}

/** 数组，或 { items: [...] } 形态都兼容 */
function asArr(v: unknown): unknown[] {
  if (Array.isArray(v)) return v
  const items = asObj(v).items
  return Array.isArray(items) ? items : []
}

function pickStr(o: Obj, ...keys: string[]): string | undefined {
  for (const k of keys) {
    const v = o[k]
    if (typeof v === 'string' && v.trim() !== '') return v
    if (typeof v === 'number' && Number.isFinite(v)) return String(v)
    if (typeof v === 'boolean') return String(v)
  }
  return undefined
}

function pickNum(o: Obj, ...keys: string[]): number | undefined {
  for (const k of keys) {
    const v = o[k]
    if (typeof v === 'number' && Number.isFinite(v)) return v
    if (typeof v === 'string' && v.trim() !== '' && Number.isFinite(Number(v))) return Number(v)
  }
  return undefined
}

function errText(e: unknown): string {
  return e instanceof Error ? e.message : String(e)
}

function normTrunkBindings(v: unknown): TrunkBindingRow[] {
  return asArr(v)
    .map((item) => {
      const o = asObj(item)
      return {
        trunkName: pickStr(o, 'TrunkName', 'trunk_name', 'trunkName') || '',
        desiredShare: pickNum(o, 'DesiredShare', 'desired_share', 'desiredShare'),
        maxConcurrent: pickNum(o, 'MaxConcurrent', 'max_concurrent', 'maxConcurrent'),
      }
    })
    .filter((t) => t.trunkName !== '')
}

function normGroupEntry(o: Obj, name: string): YamlGroupRow {
  return {
    groupName: name,
    routeGroupName: pickStr(o, 'RouteGroupName', 'route_group_name', 'routeGroupName') || '',
    concurrentLimit: pickNum(o, 'ConcurrentLimit', 'concurrent_limit', 'concurrentLimit'),
    trunks: normTrunkBindings(o.Trunks ?? o.trunks),
  }
}

/** YAML 线路组：map（组名 → 配置）或列表两种形态都归一成列表 */
function normGroupList(v: unknown): YamlGroupRow[] {
  if (Array.isArray(v)) {
    return v.map((item, i) => {
      const o = asObj(item)
      const name = pickStr(o, 'GroupName', 'group_name', 'name') || `#${i + 1}`
      return normGroupEntry(o, name)
    })
  }
  return Object.entries(asObj(v)).map(([name, cfg]) => normGroupEntry(asObj(cfg), name))
}

function normCarrierRoutes(v: unknown): CarrierRouteRow[] {
  return asArr(v).map((item) => {
    const o = asObj(item)
    return {
      name: pickStr(o, 'Name', 'name') || '',
      pattern: pickStr(o, 'Pattern', 'pattern') || '',
      lineGroup: pickStr(o, 'LineGroup', 'line_group', 'lineGroup') || '',
    }
  })
}

function normAvailableTrunks(v: unknown): AvailableTrunk[] {
  return asArr(v)
    .map((item) => {
      const o = asObj(item)
      // NSBC 的 enabled 序列化为 bool，缺省时保持 undefined 以便页面显示「未提供」
      const enabled = o.enabled ?? o.Enabled
      return {
        id: pickNum(o, 'id', 'ID'),
        name: pickStr(o, 'name', 'Name') || '',
        gatewayName: pickStr(o, 'gateway_name', 'GatewayName'),
        profileName: pickStr(o, 'profile_name', 'ProfileName'),
        kind: pickStr(o, 'kind', 'Kind'),
        host: pickStr(o, 'host', 'Host'),
        port: pickNum(o, 'port', 'Port'),
        maxChannels: pickNum(o, 'max_channels', 'MaxChannels'),
        weight: pickNum(o, 'weight', 'Weight'),
        priority: pickNum(o, 'priority', 'Priority'),
        enabled: typeof enabled === 'boolean' ? enabled : undefined,
      }
    })
    .filter((t) => t.name !== '')
}

/** 数字展示：缺省统一降级为「未提供」 */
function numText(v: number | undefined): string {
  return v === undefined ? '未提供' : String(v)
}

function shareText(v: number | undefined): string {
  return v === undefined ? '-' : v.toFixed(2)
}

// =============================================================================
// 页面
// =============================================================================

export default function Lines() {
  const tenantId = useTenantId()
  const { message } = App.useApp()

  // 线路配置概览
  const [overview, setOverview] = useState<LineOverview | null>(null)
  /** 只读列表的关键词过滤（路由组概览 / 中继绑定 / YAML 线路组 / NSBC 中继）。运营商路由是行内编辑表，不参与过滤以免保存丢行 */
  const [search, setSearch] = useState('')
  const [cfgLoading, setCfgLoading] = useState(false)
  const [cfgErr, setCfgErr] = useState('')

  // 运营商路由（本地可编辑，PUT 全量覆盖）
  const [routes, setRoutes] = useState<CarrierRouteRow[]>([])
  const [routesLoading, setRoutesLoading] = useState(false)
  const [routesSaving, setRoutesSaving] = useState(false)
  const [routesErr, setRoutesErr] = useState('')

  // YAML 线路组
  const [yamlGroups, setYamlGroups] = useState<YamlGroupRow[]>([])
  const [yamlLoading, setYamlLoading] = useState(false)
  const [yamlSaving, setYamlSaving] = useState(false)
  const [yamlErr, setYamlErr] = useState('')
  const [selectedGroup, setSelectedGroup] = useState('')
  const [yamlForm] = Form.useForm<YamlGroupFormValues>()

  // 线路状态
  const [status, setStatus] = useState<Obj>({})
  const [statusRaw, setStatusRaw] = useState('')
  const [statusLoading, setStatusLoading] = useState(false)
  const [statusErr, setStatusErr] = useState('')

  // 可用中继（NSBC 实时）
  const [trunks, setTrunks] = useState<AvailableTrunk[]>([])
  const [trunkLoading, setTrunkLoading] = useState(false)
  const [trunkErr, setTrunkErr] = useState('')
  // 中继表单 Modal
  const [trunkFormOpen, setTrunkFormOpen] = useState(false)
  const [trunkSaving, setTrunkSaving] = useState(false)
  const [editingTrunk, setEditingTrunk] = useState<AvailableTrunk | null>(null)
  const [trunkForm] = Form.useForm()

  // ---------------------------------------------------------------- 加载函数

  /** 线路配置概览 */
  const loadOverview = useCallback(async () => {
    if (!tenantId) return
    setCfgLoading(true)
    setCfgErr('')
    try {
      const res = await api.get<unknown>(`${tenantBase(tenantId)}/line-config`)
      const o = asObj(res)
      setOverview({
        tenantId: pickStr(o, 'TenantID', 'tenant_id') || tenantId,
        tenantName: pickStr(o, 'Name', 'name') || '',
        maxConcurrent: pickNum(o, 'MaxConcurrent', 'max_concurrent'),
        scenarioCount: Object.keys(asObj(o.Scenarios ?? o.scenarios)).length,
        groups: normGroupList(o.LineGroups ?? o.line_groups),
        carrierRoutes: normCarrierRoutes(o.CarrierRoutes ?? o.carrier_routes),
      })
    } catch (e) {
      setOverview(null)
      setCfgErr(errText(e))
    } finally {
      setCfgLoading(false)
    }
  }, [tenantId])

  /** 运营商路由 */
  const loadCarrierRoutes = useCallback(async () => {
    if (!tenantId) return
    setRoutesLoading(true)
    setRoutesErr('')
    try {
      const res = await api.get<unknown>(`${tenantBase(tenantId)}/carrier-routes`)
      setRoutes(normCarrierRoutes(res))
    } catch (e) {
      setRoutes([])
      setRoutesErr(errText(e))
    } finally {
      setRoutesLoading(false)
    }
  }, [tenantId])

  /** YAML 线路组列表，并保证当前选中项仍然存在 */
  const loadYamlGroups = useCallback(async () => {
    if (!tenantId) return
    setYamlLoading(true)
    setYamlErr('')
    try {
      const res = await api.get<unknown>(`${tenantBase(tenantId)}/line-groups`)
      const list = normGroupList(res)
      setYamlGroups(list)
      setSelectedGroup((prev) => {
        if (prev && list.some((g) => g.groupName === prev)) return prev
        return list.length ? list[0].groupName : ''
      })
    } catch (e) {
      setYamlGroups([])
      setSelectedGroup('')
      setYamlErr(errText(e))
    } finally {
      setYamlLoading(false)
    }
  }, [tenantId])

  /** 线路状态（后端占位，字段可能只有一个 tenant_id） */
  const loadStatus = useCallback(async () => {
    if (!tenantId) return
    setStatusLoading(true)
    setStatusErr('')
    try {
      const res = await api.get<unknown>(`${tenantBase(tenantId)}/line-status`)
      setStatus(asObj(res))
      setStatusRaw(JSON.stringify(res, null, 2))
    } catch (e) {
      setStatus({})
      setStatusRaw('')
      setStatusErr(errText(e))
    } finally {
      setStatusLoading(false)
    }
  }, [tenantId])

  /** NSBC 可用中继 */
  const loadTrunks = useCallback(async () => {
    if (!tenantId) return
    setTrunkLoading(true)
    setTrunkErr('')
    try {
      const res = await api.get<unknown>(`${tenantBase(tenantId)}/line/trunks`)
      setTrunks(normAvailableTrunks(res))
    } catch (e) {
      setTrunks([])
      setTrunkErr(errText(e))
    } finally {
      setTrunkLoading(false)
    }
  }, [tenantId])

  /** 打开新建中继弹窗 */
  const openCreateTrunk = useCallback(() => {
    setEditingTrunk(null)
    trunkForm.setFieldsValue({
      name: '',
      gatewayName: '',
      kind: 'sip',
      host: '',
      port: 5060,
      weight: 10,
      priority: 5,
      maxChannels: 30,
      enabled: true,
    })
    setTrunkFormOpen(true)
  }, [trunkForm])

  /** 打开编辑中继弹窗 */
  const openEditTrunk = useCallback(
    (row: AvailableTrunk) => {
      setEditingTrunk(row)
      trunkForm.setFieldsValue({
        name: row.name,
        gatewayName: row.gatewayName ?? '',
        kind: row.kind ?? 'sip',
        host: row.host ?? '',
        port: row.port ?? 5060,
        weight: row.weight ?? 10,
        priority: row.priority ?? 5,
        maxChannels: row.maxChannels ?? 30,
        enabled: row.enabled ?? true,
      })
      setTrunkFormOpen(true)
    },
    [trunkForm],
  )

  /** 提交新建/编辑 */
  const submitTrunk = useCallback(async () => {
    if (!tenantId) return
    const vals = await trunkForm.validateFields()
    setTrunkSaving(true)
    try {
      const payload = {
        name: vals.name,
        gateway_name: vals.gatewayName,
        kind: vals.kind,
        host: vals.host,
        port: vals.port,
        weight: vals.weight,
        priority: vals.priority,
        max_channels: vals.maxChannels,
        enabled: vals.enabled,
      }
      if (editingTrunk?.id) {
        // 编辑：PUT
        await api.put(`${tenantBase(tenantId)}/line/trunks/${editingTrunk.id}`, payload)
      } else {
        // 新建：POST
        await api.post(`${tenantBase(tenantId)}/line/trunks`, payload)
      }
      setTrunkFormOpen(false)
      void loadTrunks()
    } catch (e) {
      console.error('保存中继失败', e)
    } finally {
      setTrunkSaving(false)
    }
  }, [tenantId, trunkForm, editingTrunk, loadTrunks])

  /** 删除中继 */
  const deleteTrunk = useCallback(
    async (row: AvailableTrunk) => {
      if (!tenantId || !row.id) return
      try {
        await api.del(`${tenantBase(tenantId)}/line/trunks/${row.id}`)
        void loadTrunks()
      } catch (e) {
        console.error('删除中继失败', e)
      }
    },
    [tenantId, loadTrunks],
  )

  const reloadAll = useCallback(() => {
    void loadOverview()
    void loadCarrierRoutes()
    void loadYamlGroups()
    void loadStatus()
    void loadTrunks()
  }, [loadOverview, loadCarrierRoutes, loadYamlGroups, loadStatus, loadTrunks])

  useEffect(() => {
    void loadOverview()
  }, [loadOverview])

  useEffect(() => {
    void loadCarrierRoutes()
  }, [loadCarrierRoutes])

  useEffect(() => {
    void loadYamlGroups()
  }, [loadYamlGroups])

  useEffect(() => {
    void loadStatus()
  }, [loadStatus])

  useEffect(() => {
    void loadTrunks()
  }, [loadTrunks])

  /** 选中线路组变化时刷新右侧表单 */
  useEffect(() => {
    const g = yamlGroups.find((x) => x.groupName === selectedGroup)
    if (!g) {
      yamlForm.resetFields()
      return
    }
    yamlForm.setFieldsValue({
      route_group_name: g.routeGroupName,
      concurrent_limit: g.concurrentLimit,
      trunks: g.trunks.map((t) => ({
        trunk_name: t.trunkName,
        desired_share: t.desiredShare,
        max_concurrent: t.maxConcurrent,
      })),
    })
  }, [selectedGroup, yamlGroups, yamlForm])

  // ---------------------------------------------------------------- 派生数据

  /** 概览：线路组下的中继绑定拍平成表格 */
  const trunkBindingRows = useMemo<TrunkBindingFlat[]>(() => {
    if (!overview) return []
    return overview.groups.flatMap((g) =>
      g.trunks.map((t, i) => ({
        key: `${g.groupName}__${t.trunkName}__${i}`,
        groupName: g.groupName,
        trunkName: t.trunkName,
        desiredShare: t.desiredShare,
        maxConcurrent: t.maxConcurrent,
      })),
    )
  }, [overview])

  /** 关键词过滤后的只读列表 */
  const q = search.trim().toLowerCase()
  const match = (s: string) => !q || s.toLowerCase().includes(q)
  const filteredOverviewGroups = useMemo(
    () => (overview ? overview.groups.filter((g) => match(`${g.groupName} ${g.trunks.map((t) => t.trunkName).join(' ')}`)) : []),
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [overview, q],
  )
  const filteredTrunkBindings = useMemo(
    () => trunkBindingRows.filter((r) => match(`${r.groupName} ${r.trunkName}`)),
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [trunkBindingRows, q],
  )
  const filteredYamlGroups = useMemo(
    () => yamlGroups.filter((g) => match(g.groupName)),
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [yamlGroups, q],
  )
  const filteredTrunks = useMemo(
    () => trunks.filter((t) => match(`${t.name} ${t.gatewayName || ''} ${t.host || ''}`)),
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [trunks, q],
  )

  /** 中继名候选：输错也能手填，所以用 AutoComplete 而不是 Select */
  const trunkNameOptions = useMemo(
    () =>
      trunks.map((t) => ({
        value: t.name,
        label: [
          t.name,
          t.gatewayName ? `· ${t.gatewayName}` : '',
          t.host ? `(${t.host}${t.port ? `:${t.port}` : ''})` : '',
        ]
          .filter(Boolean)
          .join(' '),
      })),
    [trunks],
  )

  /** YAML 线路组下拉（运营商路由里选线路组时参考） */
  const groupNameOptions = useMemo(
    () => yamlGroups.map((g) => ({ value: g.groupName, label: g.groupName })),
    [yamlGroups],
  )

  // ---------------------------------------------------------------- 交互

  const updateRoute = (index: number, patch: Partial<CarrierRouteRow>) => {
    setRoutes((prev) => prev.map((r, i) => (i === index ? { ...r, ...patch } : r)))
  }

  const addRoute = () => {
    setRoutes((prev) => [...prev, { name: '', pattern: '', lineGroup: '' }])
  }

  const removeRoute = (index: number) => {
    setRoutes((prev) => prev.filter((_, i) => i !== index))
  }

  /** 保存运营商路由：本地先校验，再全量 PUT */
  const onSaveRoutes = async () => {
    if (!tenantId) return
    for (const r of routes) {
      if (!r.name.trim()) {
        message.error('运营商路由名称不能为空')
        return
      }
      if (!r.pattern.trim()) {
        message.error(`路由「${r.name}」的号段正则不能为空`)
        return
      }
      try {
        new RegExp(r.pattern)
      } catch (e) {
        message.error(`路由「${r.name}」的正则无效：${errText(e)}`)
        return
      }
      if (!r.lineGroup.trim()) {
        message.error(`路由「${r.name}」未指定线路组`)
        return
      }
    }
    setRoutesSaving(true)
    try {
      await api.put(
        `${tenantBase(tenantId)}/carrier-routes`,
        routes.map((r) => ({
          Name: r.name.trim(),
          Pattern: r.pattern.trim(),
          LineGroup: r.lineGroup.trim(),
        })),
      )
      message.success('运营商路由已保存到租户 YAML')
      await loadCarrierRoutes()
      await loadOverview()
    } catch (e) {
      message.error(`保存运营商路由失败：${errText(e)}`)
    } finally {
      setRoutesSaving(false)
    }
  }

  /** 保存当前选中的 YAML 线路组（PUT 为整体覆盖） */
  const onSaveYamlGroup = async () => {
    if (!tenantId || !selectedGroup) return
    let values: YamlGroupFormValues
    try {
      values = await yamlForm.validateFields()
    } catch {
      return
    }
    const trunksPayload = (values.trunks || [])
      .filter((t) => (t.trunk_name || '').trim() !== '')
      .map((t) => ({
        TrunkName: (t.trunk_name || '').trim(),
        DesiredShare: t.desired_share ?? 0,
        MaxConcurrent: t.max_concurrent ?? 0,
      }))
    setYamlSaving(true)
    try {
      await api.put(`${tenantBase(tenantId)}/line-groups/${encodeURIComponent(selectedGroup)}`, {
        RouteGroupName: (values.route_group_name || '').trim(),
        ConcurrentLimit: values.concurrent_limit ?? 0,
        Trunks: trunksPayload,
      })
      message.success(`线路组「${selectedGroup}」已保存到租户 YAML`)
      await loadYamlGroups()
      await loadOverview()
    } catch (e) {
      message.error(`保存线路组失败：${errText(e)}`)
    } finally {
      setYamlSaving(false)
    }
  }

  // ---------------------------------------------------------------- 列定义

  const routeGroupColumns: TableColumnsType<YamlGroupRow> = [
    {
      title: '线路组',
      dataIndex: 'groupName',
      width: 180,
      render: (v: string) => <span className="mono">{v}</span>,
    },
    {
      title: '映射 route group',
      dataIndex: 'routeGroupName',
      width: 180,
      render: (v: string) => v || <span className="muted">未配置</span>,
    },
    {
      title: '并发上限',
      dataIndex: 'concurrentLimit',
      width: 100,
      align: 'center',
      render: (v: number | undefined) => (v === undefined ? <span className="muted">未提供</span> : v),
    },
    {
      title: '绑定中继',
      dataIndex: 'trunks',
      render: (v: TrunkBindingRow[]) =>
        v.length ? (
          <Space size={[4, 4]} wrap>
            {v.map((t, i) => (
              <Tag key={`${t.trunkName}-${i}`} color="blue" className="mono" style={{ marginInlineEnd: 0 }}>
                {t.trunkName}
              </Tag>
            ))}
          </Space>
        ) : (
          <span className="muted">未绑定</span>
        ),
    },
  ]

  const trunkBindingColumns: TableColumnsType<TrunkBindingFlat> = [
    { title: '线路组', dataIndex: 'groupName', width: 180, render: (v: string) => <span className="mono">{v}</span> },
    { title: '中继名', dataIndex: 'trunkName', width: 220, render: (v: string) => <span className="mono">{v}</span> },
    {
      title: '期望占比',
      dataIndex: 'desiredShare',
      width: 110,
      align: 'center',
      render: (v: number | undefined) => shareText(v),
    },
    {
      title: '最大并发',
      dataIndex: 'maxConcurrent',
      width: 110,
      align: 'center',
      render: (v: number | undefined) => (v === undefined ? '-' : v),
    },
  ]

  const carrierRouteColumns: TableColumnsType<CarrierRouteRow> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 200,
      render: (_: unknown, row, index) => (
        <Input
          size="small"
          value={row.name}
          placeholder="如 移动号段"
          onChange={(e) => updateRoute(index, { name: e.target.value })}
        />
      ),
    },
    {
      title: '号段正则（pattern）',
      dataIndex: 'pattern',
      render: (_: unknown, row, index) => (
        <Input
          size="small"
          className="mono"
          value={row.pattern}
          placeholder="如 ^1(3[4-9]|5[0-2])"
          onChange={(e) => updateRoute(index, { pattern: e.target.value })}
        />
      ),
    },
    {
      title: '线路组（line_group）',
      dataIndex: 'lineGroup',
      width: 220,
      render: (_: unknown, row, index) => (
        <AutoComplete
          size="small"
          style={{ width: '100%' }}
          value={row.lineGroup}
          options={groupNameOptions}
          placeholder="选已有线路组或手填"
          onChange={(v: string) => updateRoute(index, { lineGroup: v })}
        />
      ),
    },
    {
      title: '操作',
      key: 'action',
      width: 90,
      align: 'right',
      render: (_: unknown, _row, index) => (
        <Button
          type="link"
          size="small"
          danger
          icon={<DeleteOutlined />}
          onClick={() => removeRoute(index)}
        >
          删除
        </Button>
      ),
    },
  ]

  const yamlGroupColumns: TableColumnsType<YamlGroupRow> = [
    {
      title: '线路组',
      dataIndex: 'groupName',
      render: (v: string) => <span className="mono">{v}</span>,
    },
    {
      title: '中继',
      dataIndex: 'trunks',
      width: 66,
      align: 'center',
      render: (v: TrunkBindingRow[]) => v.length,
    },
  ]

  const trunkColumns: TableColumnsType<AvailableTrunk> = [
    {
      title: '中继名',
      dataIndex: 'name',
      width: 180,
      render: (v: string, row) => (
        <div>
          <div className="mono" style={{ fontWeight: 600 }}>
            {v}
          </div>
          {row.id !== undefined && <div className="muted mono">id: {row.id}</div>}
        </div>
      ),
    },
    {
      title: '网关',
      dataIndex: 'gatewayName',
      width: 150,
      render: (v: string | undefined) => v || <span className="muted">-</span>,
    },
    {
      title: '类型',
      dataIndex: 'kind',
      width: 100,
      align: 'center',
      render: (v: string | undefined) => (v ? <Tag>{v}</Tag> : <span className="muted">-</span>),
    },
    {
      title: '地址',
      dataIndex: 'host',
      width: 180,
      render: (v: string | undefined, row) =>
        v ? (
          <span className="mono">
            {v}
            {row.port ? `:${row.port}` : ''}
          </span>
        ) : (
          <span className="muted">-</span>
        ),
    },
    {
      title: '最大并发',
      dataIndex: 'maxChannels',
      width: 100,
      align: 'center',
      render: (v: number | undefined) => (v === undefined ? '-' : v),
    },
    {
      title: '权重 / 优先级',
      key: 'weight',
      width: 130,
      align: 'center',
      render: (_: unknown, row) => `${row.weight ?? '-'} / ${row.priority ?? '-'}`,
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 88,
      align: 'center',
      render: (v: boolean | undefined) =>
        v === undefined ? (
          <span className="muted">未提供</span>
        ) : (
          <Tag color={v ? 'green' : 'default'}>{v ? '启用' : '停用'}</Tag>
        ),
    },
    {
      title: '操作',
      key: 'actions',
      width: 140,
      align: 'center',
      render: (_: unknown, row) => (
        <Space size={4}>
          <Button
            size="small"
            type="link"
            icon={<EditOutlined />}
            onClick={() => openEditTrunk(row)}
          >
            编辑
          </Button>
          <Popconfirm
            title="删除中继"
            description={`确定删除「${row.name}」吗？`}
            onConfirm={() => void deleteTrunk(row)}
            okText="删除"
            cancelText="取消"
            okButtonProps={{ danger: true }}
          >
            <Button size="small" type="link" danger icon={<DeleteOutlined />}>
              删除
            </Button>
          </Popconfirm>
        </Space>
      ),
    },
  ]

  // 线路状态展示字段：后端目前是占位实现，缺什么就显示「未提供」
  const statusItems = [
    {
      key: 'tenant',
      label: '租户 ID',
      children: pickStr(status, 'tenant_id', 'TenantID') || tenantId || '未提供',
    },
    {
      key: 'active',
      label: '在线呼叫',
      children: numText(pickNum(status, 'active_calls', 'activeCalls', 'active', 'sessions')),
    },
    {
      key: 'concurrent',
      label: '并发上限',
      children: numText(pickNum(status, 'max_concurrent', 'maxConcurrent')),
    },
    {
      key: 'groups',
      label: '线路组数',
      children: numText(pickNum(status, 'line_groups', 'lineGroups', 'groups')),
    },
    {
      key: 'trunks',
      label: '中继数',
      children: numText(pickNum(status, 'trunks', 'trunk_count', 'trunkCount')),
    },
    {
      key: 'updated',
      label: '更新时间',
      children: pickStr(status, 'updated_at', 'UpdatedAt') || '未提供',
    },
  ]

  const anyLoading = cfgLoading || routesLoading || yamlLoading || statusLoading || trunkLoading

  return (
    <Space direction="vertical" size={12} style={{ width: '100%' }}>
      {/* ---------------- 页头：说明 + 与数据库线路组页的关系 ---------------- */}
      <Card
        size="small"
        title="线路中心"
        extra={
          <Space>
            <Input
              allowClear
              size="small"
              prefix={<SearchOutlined />}
              placeholder="搜索线路组 / 中继"
              style={{ width: 220 }}
              value={search}
              onChange={(e) => setSearch(e.target.value)}
            />
            <Button size="small" icon={<ReloadOutlined />} loading={anyLoading} onClick={reloadAll}>
              刷新全部
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          <Alert
            type="info"
            showIcon
            message="本页管理租户 YAML 侧的线路配置（线路组 / 运营商路由 / 线路状态 / NSBC 中继）"
            description={
              <div>
                线路组在本系统里有两份数据：YAML 侧的 <code>line_groups</code>（本页第 3 块，供
                linegroup 包做并发硬控与中继权重分配）与数据库表 <code>line_groups</code>（外呼任务实际引用的线路组）。
                数据库线路组请前往{' '}
                <Link to="/line-groups">线路组页</Link> 维护。
              </div>
            }
          />
          {!tenantId && <Alert type="warning" showIcon message="未获取到租户 ID，请重新登录或切换租户后再试" />}
        </Space>
      </Card>

      {/* ---------------- 1. 线路配置概览 ---------------- */}
      <Card
        size="small"
        title="线路配置概览（GET /line-config）"
        extra={
          <Button size="small" icon={<ReloadOutlined />} loading={cfgLoading} onClick={() => void loadOverview()}>
            刷新
          </Button>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          {cfgErr && (
            <Alert
              type="error"
              showIcon
              message="加载线路配置失败"
              description={<span className="mono">{cfgErr}</span>}
            />
          )}
          {!cfgErr && overview && (
            <>
              <Descriptions
                size="small"
                column={4}
                items={[
                  { key: 'tenant', label: '租户', children: overview.tenantId || '未提供' },
                  { key: 'name', label: '租户名称', children: overview.tenantName || '未提供' },
                  { key: 'max', label: '租户并发上限', children: numText(overview.maxConcurrent) },
                  { key: 'sc', label: '场景数', children: overview.scenarioCount },
                  { key: 'cr', label: '运营商路由数', children: overview.carrierRoutes.length },
                ]}
              />
              <Typography.Text strong style={{ fontSize: 12 }}>
                路由组（route_groups）· 共 {overview.groups.length} 个
              </Typography.Text>
              <Table<YamlGroupRow>
                size="small"
                rowKey="groupName"
                columns={routeGroupColumns}
                dataSource={filteredOverviewGroups}
                pagination={false}
                scroll={{ x: 760 }}
                locale={{ emptyText: '租户 YAML 中暂无 line_groups 配置' }}
              />
              <Typography.Text strong style={{ fontSize: 12 }}>
                中继绑定（trunks）· 共 {trunkBindingRows.length} 条
              </Typography.Text>
              <Table<TrunkBindingFlat>
                size="small"
                rowKey="key"
                columns={trunkBindingColumns}
                dataSource={filteredTrunkBindings}
                pagination={false}
                scroll={{ x: 620 }}
                locale={{ emptyText: '线路组下暂无中继绑定' }}
              />
            </>
          )}
          {!cfgErr && !overview && !cfgLoading && (
            <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="暂无线路配置数据" />
          )}
        </Space>
      </Card>

      {/* ---------------- 2. 运营商路由 ---------------- */}
      <Card
        size="small"
        title="运营商路由（GET / PUT /carrier-routes）"
        extra={
          <Space>
            <Button size="small" icon={<PlusOutlined />} onClick={addRoute}>
              新增一行
            </Button>
            <Button
              size="small"
              icon={<ReloadOutlined />}
              loading={routesLoading}
              onClick={() => void loadCarrierRoutes()}
            >
              重新加载
            </Button>
            <Button
              size="small"
              type="primary"
              icon={<SaveOutlined />}
              loading={routesSaving}
              onClick={() => void onSaveRoutes()}
            >
              保存
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          <Alert
            type="info"
            showIcon
            message="号段正则匹配被叫号，命中后走对应线路组；保存时整表覆盖租户 YAML 的 carrier_routes"
          />
          {routesErr && (
            <Alert
              type="error"
              showIcon
              message="加载运营商路由失败"
              description={<span className="mono">{routesErr}</span>}
            />
          )}
          <Table<CarrierRouteRow>
            size="small"
            rowKey={(_, index) => String(index)}
            columns={carrierRouteColumns}
            dataSource={routes}
            loading={routesLoading}
            pagination={false}
            scroll={{ x: 820 }}
            locale={{ emptyText: '暂无运营商路由，点击右上角「新增一行」开始' }}
          />
        </Space>
      </Card>

      {/* ---------------- 3. YAML 线路组 ---------------- */}
      <Card
        size="small"
        title="线路组配置（YAML 侧 GET / PUT /line-groups）"
        extra={
          <Button size="small" icon={<ReloadOutlined />} loading={yamlLoading} onClick={() => void loadYamlGroups()}>
            刷新
          </Button>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          {yamlErr && (
            <Alert
              type="error"
              showIcon
              message="加载 YAML 线路组失败"
              description={<span className="mono">{yamlErr}</span>}
            />
          )}
          <Row gutter={12}>
            <Col xs={24} md={8}>
              <Table<YamlGroupRow>
                size="small"
                rowKey="groupName"
                columns={yamlGroupColumns}
                dataSource={filteredYamlGroups}
                loading={yamlLoading}
                pagination={false}
                onRow={(row) => ({
                  onClick: () => setSelectedGroup(row.groupName),
                  style: { cursor: 'pointer' },
                })}
                rowClassName={(row) => (row.groupName === selectedGroup ? 'ant-table-row-selected' : '')}
                locale={{ emptyText: '租户 YAML 中暂无线路组' }}
              />
            </Col>
            <Col xs={24} md={16}>
              {!selectedGroup ? (
                <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="请选择左侧线路组进行编辑" />
              ) : (
                <Form form={yamlForm} layout="vertical" size="small">
                  <Space size={12} style={{ display: 'flex' }} align="start">
                    <Form.Item label="线路组名（group_name）" style={{ flex: 1 }}>
                      <Input value={selectedGroup} disabled className="mono" />
                    </Form.Item>
                    <Form.Item
                      label="映射 route group（route_group_name）"
                      name="route_group_name"
                      style={{ flex: 1 }}
                      tooltip="映射到 NSBC 的 route group 名"
                    >
                      <Input placeholder="如 customer" className="mono" />
                    </Form.Item>
                    <Form.Item
                      label="并发上限（concurrent_limit）"
                      name="concurrent_limit"
                      style={{ flex: 1 }}
                      tooltip="AI Agent 侧硬控并发上限"
                    >
                      <InputNumber min={0} max={100000} style={{ width: '100%' }} />
                    </Form.Item>
                  </Space>

                  <Typography.Text strong style={{ fontSize: 12 }}>
                    中继绑定（trunks）
                  </Typography.Text>
                  <Form.List name="trunks">
                    {(fields, { add, remove }) => (
                      <Space direction="vertical" size={8} style={{ width: '100%', marginTop: 6 }}>
                        {fields.map(({ key, name, ...restField }) => (
                          <Space key={key} size={8} align="baseline" style={{ display: 'flex', width: '100%' }}>
                            <Form.Item
                              {...restField}
                              name={[name, 'trunk_name']}
                              rules={[{ required: true, message: '请输入中继名' }]}
                              style={{ flex: 1, marginBottom: 0 }}
                            >
                              <AutoComplete
                                options={trunkNameOptions}
                                placeholder="NSBC 中继名（可手填）"
                                className="mono"
                              />
                            </Form.Item>
                            <Form.Item
                              {...restField}
                              name={[name, 'desired_share']}
                              style={{ width: 140, marginBottom: 0 }}
                              tooltip="期望流量占比，0 ~ 1"
                            >
                              <InputNumber min={0} max={1} step={0.1} style={{ width: '100%' }} placeholder="占比" />
                            </Form.Item>
                            <Form.Item
                              {...restField}
                              name={[name, 'max_concurrent']}
                              style={{ width: 150, marginBottom: 0 }}
                              tooltip="对应 NSBC 中继的 max_channels"
                            >
                              <InputNumber min={0} max={100000} style={{ width: '100%' }} placeholder="最大并发" />
                            </Form.Item>
                            <Button danger size="small" icon={<DeleteOutlined />} onClick={() => remove(name)}>
                              移除
                            </Button>
                          </Space>
                        ))}
                        <Space>
                          <Button
                            type="dashed"
                            size="small"
                            icon={<PlusOutlined />}
                            onClick={() => add({ trunk_name: '', desired_share: 0, max_concurrent: 0 })}
                          >
                            添加中继绑定
                          </Button>
                          <Button
                            type="primary"
                            size="small"
                            icon={<SaveOutlined />}
                            loading={yamlSaving}
                            onClick={() => void onSaveYamlGroup()}
                          >
                            保存到 YAML
                          </Button>
                        </Space>
                      </Space>
                    )}
                  </Form.List>
                  <Typography.Text type="secondary" style={{ fontSize: 11 }}>
                    保存为整体覆盖（PUT /line-groups/{selectedGroup}），未填字段会按 0 写入。
                  </Typography.Text>
                </Form>
              )}
            </Col>
          </Row>
        </Space>
      </Card>

      {/* ---------------- 4. 线路状态 ---------------- */}
      <Card
        size="small"
        title="线路状态（GET /line-status）"
        extra={
          <Button size="small" icon={<ReloadOutlined />} loading={statusLoading} onClick={() => void loadStatus()}>
            刷新
          </Button>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          <Alert
            type="info"
            showIcon
            message="后端 /line-status 目前为占位实现（只返回 tenant_id），未返回的字段统一显示「未提供」"
          />
          {statusErr && (
            <Alert
              type="error"
              showIcon
              message="加载线路状态失败"
              description={<span className="mono">{statusErr}</span>}
            />
          )}
          <Descriptions size="small" bordered column={3} items={statusItems} />
          {statusRaw && (
            <div>
              <Typography.Text type="secondary" style={{ fontSize: 11 }}>
                原始响应
              </Typography.Text>
              <Typography.Paragraph
                className="mono"
                type="secondary"
                style={{ fontSize: 11, whiteSpace: 'pre-wrap', marginBottom: 0 }}
              >
                {statusRaw}
              </Typography.Paragraph>
            </div>
          )}
        </Space>
      </Card>

      {/* ---------------- 5. 可用中继 ---------------- */}
      <Card
        size="small"
        title="可用中继（GET /line/available-trunks，源 NSBC /ext/v1/trunks）"
        extra={
          <Space size={4}>
            <Button
              size="small"
              type="primary"
              icon={<PlusOutlined />}
              onClick={openCreateTrunk}
            >
              新建中继
            </Button>
            <Button size="small" icon={<ReloadOutlined />} loading={trunkLoading} onClick={() => void loadTrunks()}>
              刷新
            </Button>
          </Space>
        }
      >
        <Space direction="vertical" size={8} style={{ width: '100%' }}>
          {trunkErr && (
            <Alert
              type="error"
              showIcon
              message="拉取 NSBC 中继失败"
              description={
                <div>
                  <div className="mono">{trunkErr}</div>
                  <div className="muted" style={{ marginTop: 4 }}>
                    请检查后端环境变量 NSBC_BASE / NSBC_EXT_KEY / NSBC_TENANT_ID，或先在 NSBC 中配置中继。
                  </div>
                </div>
              }
            />
          )}
          {!trunkErr && (
            <Typography.Text type="secondary" style={{ fontSize: 11 }}>
              共 {trunks.length} 个中继（实时来自 NSBC，绑定线路组时填中继名称）
            </Typography.Text>
          )}
          <Table<AvailableTrunk>
            size="small"
            rowKey={(row) => String(row.id ?? row.name)}
            columns={trunkColumns}
            dataSource={filteredTrunks}
            loading={trunkLoading}
            pagination={false}
            scroll={{ x: 1140 }}
            locale={{ emptyText: trunkErr ? '中继不可用（见上方错误）' : 'NSBC 中暂无中继' }}
          />
        </Space>
      </Card>

      {/* 中继新建/编辑 Modal */}
      <Modal
        title={editingTrunk ? `编辑中继「${editingTrunk.name}」` : '新建中继'}
        open={trunkFormOpen}
        onOk={() => void submitTrunk()}
        onCancel={() => setTrunkFormOpen(false)}
        confirmLoading={trunkSaving}
        width={560}
        destroyOnClose
      >
        <Form form={trunkForm} layout="vertical" size="small">
          <Form.Item
            name="name"
            label="中继名称"
            rules={[{ required: true, message: '请输入中继名称' }]}
          >
            <Input placeholder="如：gw-shanghai-01" />
          </Form.Item>
          <Form.Item name="gatewayName" label="网关名称">
            <Input placeholder="如：gw-shanghai-01（可空）" />
          </Form.Item>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="kind" label="类型">
                <Select
                  options={[
                    { value: 'sip', label: 'SIP' },
                    { value: 'iax', label: 'IAX' },
                    { value: 'gateway', label: 'Gateway' },
                  ]}
                />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="host" label="对端地址">
                <Input placeholder="如：192.168.1.100" />
              </Form.Item>
            </Col>
          </Row>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="port" label="端口">
                <InputNumber min={1} max={65535} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="maxChannels" label="最大并发">
                <InputNumber min={1} max={1000} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
          </Row>
          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="weight" label="权重">
                <InputNumber min={1} max={100} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="priority" label="优先级">
                <InputNumber min={1} max={100} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
          </Row>
          <Form.Item name="enabled" label="启用" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>
        </Form>
      </Modal>
    </Space>
  )
}
