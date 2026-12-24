import { useEffect, useMemo, useRef, useState } from 'react'
import type { ChangeEvent as ReactChangeEvent, MouseEvent as ReactMouseEvent, ReactNode } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Checkbox,
  Drawer,
  Dropdown,
  Empty,
  Input,
  InputNumber,
  Modal,
  Radio,
  Select,
  Slider,
  Space,
  Switch,
  Spin,
  Table,
  Tag,
  Tooltip,
  Typography,
  Upload,
} from 'antd'
import type { TableProps } from 'antd'
import {
  AudioOutlined,
  CheckCircleOutlined,
  CloudUploadOutlined,
  CopyOutlined,
  DeleteOutlined,
  DownloadOutlined,
  EditOutlined,
  ExportOutlined,
  ImportOutlined,
  LinkOutlined,
  PlusOutlined,
  PlayCircleOutlined,
  ReloadOutlined,
  SaveOutlined,
} from '@ant-design/icons'
import { api, getToken, qs, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'
import { useSearchParams } from 'react-router-dom'

const { Text } = Typography

/** 内容段：TTS 文本或录音文件 */
interface FlowContent {
  seq: number
  ctype: 'tts_text' | 'audio_file'
  text: string
  audio_path: string
  speech_rate: number
}

/** 关键词路由：命中 match_re 后跳到 goto_key */
interface FlowKey {
  match_re: string
  goto_key: string
  weight: number
}

/** 节点动作 */
interface FlowAction {
  type: string
  target?: string
  dest?: string
  url?: string
  method?: string
}

/** 不匹配兜底 */
interface FlowFallback {
  repeat_max?: number
  /** 重复超限后跳转（不匹配） */
  after?: string
  /** 静音超时后跳转（每节点独立指定，优先于模板级 globals.silence） */
  silence?: string
}

/** 话术节点（后端 flow_nodes） */
interface FlowNode {
  node_key: string
  node_seq: number
  name: string
  description: string
  node_type: string
  scene: string
  mode: string
  b_interrupt: boolean
  adjust_keyword: string
  min_speak_ms: number
  min_pause_ms: number
  max_waiting_ms: number
  max_recording_ms: number
  gain: number
  retry: number
  action_json: FlowAction
  fallback_json: FlowFallback
  position_x: number
  position_y: number
  disabled: boolean
  contents: FlowContent[]
  keys: FlowKey[]
  /** 继承自父模板的节点为只读 */
  inherited?: boolean
}

/** 全局跳转节点配置 + 逻辑收敛（意图分类服务）配置 */
interface FlowGlobals {
  mismatch?: string
  silence?: string
  public?: string
  /** 是否启用逻辑收敛（调用意图分类服务做关键词之外的语义判定） */
  logic_converge_enabled?: boolean
  /** 逻辑收敛服务地址，如 http://127.0.0.1:18880/classify */
  logic_converge_endpoint?: string
  /** 超时（毫秒），缺省 300 */
  logic_converge_timeout_ms?: number
}

/** 话术模板（后端 flow_templates） */
interface FlowTemplate {
  template_id?: number
  name: string
  description: string
  status: string
  version: number
  entry_node: string
  root_id: number
  node_count: number
  globals_json: FlowGlobals
  created_at?: string
  updated_at?: string
}

/** GET /flow/templates/{id} 返回整棵树 */
interface FlowTree {
  template: FlowTemplate
  nodes: FlowNode[]
}

/** 校验结果项 */
interface ValError {
  level: string
  code: string
  node_key?: string
  message: string
}

/** 对话模拟响应 */
interface SimResult {
  say?: string
  from?: string
  to?: string
  matched?: boolean
  keyword?: string
  action?: string
  intent?: string
}

interface SimMsg {
  role: 'ai' | 'user'
  text: string
  meta?: string
}

const STATUS_LABEL: Record<string, string> = { draft: '草稿', published: '已发布', archived: '已归档' }
const STATUS_COLOR: Record<string, string> = { draft: 'default', published: 'green', archived: 'orange' }
const NODE_TYPE_LABEL: Record<string, string> = { tts_text: 'TTS', audio_file: '录音', mixed: '混合' }
const NODE_TYPE_COLOR: Record<string, string> = { tts_text: 'blue', audio_file: 'orange', mixed: 'purple' }
const NODE_TYPE_OPTIONS = [
  { value: 'tts_text', label: 'TTS 文字' },
  { value: 'audio_file', label: '真人录音' },
  { value: 'mixed', label: '多段混合' },
]
const CTYPE_OPTIONS = [
  { value: 'tts_text', label: 'TTS 文字' },
  { value: 'audio_file', label: '录音文件' },
]
const SCENE_OPTIONS = [
  { value: 'unknown', label: '未知' },
  { value: 'positive', label: '肯定' },
  { value: 'negative', label: '否定' },
  { value: 'strong_reject', label: '强烈拒绝' },
  { value: 'key_node', label: '关键节点' },
  { value: 'sms', label: '短信' },
  { value: 'retain', label: '挽留' },
  { value: 'judge', label: '判断' },
]
const SCENE_LABEL: Record<string, string> = SCENE_OPTIONS.reduce<Record<string, string>>((acc, o) => {
  acc[o.value] = o.label
  return acc
}, {})
const MODE_OPTIONS = [
  { value: 'barge_in', label: '支持打断' },
  { value: 'no_barge_in', label: '不打断' },
  { value: 'demand_barge', label: '按需打断' },
]
const MODE_LABEL: Record<string, string> = MODE_OPTIONS.reduce<Record<string, string>>((acc, o) => {
  acc[o.value] = o.label
  return acc
}, {})
const ACTION_OPTIONS = [
  { value: 'next', label: '下一个' },
  { value: 'goto', label: '跳转节点' },
  { value: 'repeat', label: '再说一遍' },
  { value: 'hangup', label: '挂断' },
  { value: 'transfer', label: '转人工' },
  { value: 'retain', label: '挽留' },
  { value: 'ask_back', label: '反问' },
  { value: 'dtmf', label: '按键识别' },
  { value: 'api_call', label: '外部请求' },
  { value: 'jump_flow', label: '跳转流程' },
  { value: 'seat_group', label: '座席组' },
]
const ACTION_LABEL: Record<string, string> = ACTION_OPTIONS.reduce<Record<string, string>>((acc, o) => {
  acc[o.value] = o.label
  return acc
}, {})

/** 错误对象转可读文本 */
function errText(e: unknown): string {
  if (e instanceof Error) return e.message
  if (typeof e === 'string') return e
  return '未知错误'
}

/** 触发浏览器下载（导出 YAML 用） */
function downloadText(filename: string, text: string) {
  const blob = new Blob([text], { type: 'application/x-yaml;charset=utf-8' })
  const url = URL.createObjectURL(blob)
  const a = document.createElement('a')
  a.href = url
  a.download = filename
  a.click()
  URL.revokeObjectURL(url)
}

function fmtTime(t?: string): string {
  if (!t) return '-'
  const d = new Date(t)
  return Number.isNaN(d.getTime()) ? t : d.toLocaleString('zh-CN')
}

/** 节点卡片上的话术预览 */
function nodePreview(n: FlowNode): string {
  const tts = n.contents.find((c) => c.ctype === 'tts_text' && c.text)
  if (tts) return tts.text
  const audio = n.contents.find((c) => c.ctype === 'audio_file' && c.audio_path)
  if (audio) return `🔊 ${audio.audio_path}`
  return '（无内容）'
}

/** 录音路径 → 可播放 URL（后端把 SOUNDS_DIR 挂在 /sounds 下，无需鉴权） */
function audioSrc(path?: string): string {
  const p = (path || '').trim()
  if (!p) return ''
  if (/^https?:\/\//i.test(p)) return p
  const name = p.startsWith('sounds/') ? p.slice('sounds/'.length) : p.split('/').pop() || p
  return `/sounds/${name}`
}

/**
 * 批量关键词解析：支持几万条粘贴。
 * - 每行一个词；`#` 开头视为注释
 * - 行内可写 `词=>node_key` 或 `词<TAB>node_key` 单独指定目标节点
 * - splitMore 为真时，同一行再按 , ， ; ； 、 | 拆成多个词（正则里的 | 会被拆成并列词，语义等价）
 */
function parseKeywordText(
  raw: string,
  defaultTarget: string,
  splitMore: boolean,
): { rows: { re: string; target: string }[]; dup: number; invalid: number } {
  const out: { re: string; target: string }[] = []
  let invalid = 0
  raw.split(/\r?\n/).forEach((line) => {
    let s = line.trim()
    if (!s || s.startsWith('#')) return
    let target = defaultTarget
    const m = s.match(/^(.*?)(?:\s*=>\s*|\t+)\s*([A-Za-z0-9_]+)\s*$/)
    if (m) {
      s = m[1].trim()
      target = m[2].trim()
    }
    if (!s) return
    const parts = splitMore ? s.split(/[,，;；、|]+/) : [s]
    parts.forEach((p) => {
      const t = p.trim()
      if (!t) return
      if (!target) {
        invalid++
        return
      }
      out.push({ re: t, target })
    })
  })
  const seen = new Set<string>()
  const rows: { re: string; target: string }[] = []
  let dup = 0
  out.forEach((o) => {
    const k = `${o.re}|${o.target}`
    if (seen.has(k)) {
      dup++
      return
    }
    seen.add(k)
    rows.push(o)
  })
  return { rows, dup, invalid }
}

/** 新建节点（默认值对齐旧页面） */
function makeNode(key: string, seq: number, name: string, text: string, actionType: string): FlowNode {
  return {
    node_key: key,
    node_seq: seq,
    name,
    description: '',
    node_type: 'tts_text',
    scene: 'unknown',
    mode: 'barge_in',
    b_interrupt: false,
    adjust_keyword: '',
    min_speak_ms: 300,
    min_pause_ms: 200,
    max_waiting_ms: 5000,
    max_recording_ms: 15000,
    gain: 1,
    retry: 2,
    action_json: { type: actionType },
    fallback_json: {},
    position_x: 60 + (seq % 3) * 230,
    position_y: 60 + Math.floor(seq / 3) * 130,
    disabled: false,
    contents: [{ seq: 1, ctype: 'tts_text', text, audio_path: '', speech_rate: 1 }],
    keys: [],
  }
}

function emptyTree(): FlowTree {
  return {
    template: {
      name: '',
      description: '',
      status: 'draft',
      version: 1,
      entry_node: '',
      root_id: 0,
      node_count: 0,
      globals_json: {},
    },
    nodes: [],
  }
}

/** 后端返回的数据可能缺字段，统一补齐默认值后再编辑 */
function normalizeTree(input: FlowTree): FlowTree {
  const template: FlowTemplate = {
    ...input.template,
    name: input.template?.name || '',
    description: input.template?.description || '',
    status: input.template?.status || 'draft',
    version: typeof input.template?.version === 'number' ? input.template.version : 1,
    entry_node: input.template?.entry_node || '',
    root_id: input.template?.root_id || 0,
    node_count: input.template?.node_count || 0,
    globals_json: input.template?.globals_json && typeof input.template.globals_json === 'object' ? input.template.globals_json : {},
  }
  const nodes = (Array.isArray(input.nodes) ? input.nodes : []).map((raw, i) => {
    const n: FlowNode = {
      ...raw,
      node_key: raw?.node_key || `node_${i}`,
      node_seq: typeof raw?.node_seq === 'number' ? raw.node_seq : i,
      name: raw?.name || '',
      description: raw?.description || '',
      node_type: raw?.node_type || 'tts_text',
      scene: raw?.scene || 'unknown',
      mode: raw?.mode || 'barge_in',
      b_interrupt: !!raw?.b_interrupt,
      adjust_keyword: raw?.adjust_keyword || '',
      min_speak_ms: typeof raw?.min_speak_ms === 'number' ? raw.min_speak_ms : 300,
      min_pause_ms: typeof raw?.min_pause_ms === 'number' ? raw.min_pause_ms : 200,
      max_waiting_ms: typeof raw?.max_waiting_ms === 'number' ? raw.max_waiting_ms : 5000,
      max_recording_ms: typeof raw?.max_recording_ms === 'number' ? raw.max_recording_ms : 15000,
      gain: typeof raw?.gain === 'number' && raw.gain > 0 ? raw.gain : 1,
      retry: typeof raw?.retry === 'number' ? raw.retry : 2,
      action_json: raw?.action_json && typeof raw.action_json === 'object' ? raw.action_json : { type: 'next' },
      fallback_json: raw?.fallback_json && typeof raw.fallback_json === 'object' ? raw.fallback_json : {},
      position_x: typeof raw?.position_x === 'number' ? raw.position_x : 60 + (i % 3) * 230,
      position_y: typeof raw?.position_y === 'number' ? raw.position_y : 60 + Math.floor(i / 3) * 130,
      disabled: !!raw?.disabled,
      contents: (Array.isArray(raw?.contents) ? raw.contents : []).map((c, j) => ({
        seq: typeof c.seq === 'number' ? c.seq : j + 1,
        ctype: c.ctype === 'audio_file' ? 'audio_file' : 'tts_text',
        text: c.text || '',
        audio_path: c.audio_path || '',
        speech_rate: typeof c.speech_rate === 'number' && c.speech_rate > 0 ? c.speech_rate : 1,
      })),
      keys: (Array.isArray(raw?.keys) ? raw.keys : []).map((k) => ({
        match_re: k.match_re || '',
        goto_key: k.goto_key || '',
        weight: typeof k.weight === 'number' ? k.weight : 0,
      })),
    }
    if (!n.action_json.type) n.action_json.type = 'next'
    return n
  })
  return { template, nodes }
}

/** 右侧属性面板的小标题 */
function Field({ label, hint, children }: { label: string; hint?: string; children: ReactNode }) {
  return (
    <div style={{ marginBottom: 8 }}>
      <div style={{ fontSize: 12, color: '#64748b', marginBottom: 4 }}>{label}</div>
      {children}
      {hint ? <div style={{ fontSize: 11, color: '#94a3b8', marginTop: 2 }}>{hint}</div> : null}
    </div>
  )
}

export default function FlowEditor() {
  const { message, modal } = App.useApp()
  const tid = useTenantId()
  const flow = useMemo(() => (tid ? `${tenantBase(tid)}/flow` : ''), [tid])

  // ===== 从 URL 读 scenario 参数（话术模板编排入口） =====
  const [searchParams] = useSearchParams()
  const scenarioId = searchParams.get('scenario') || ''

  // ===== 列表状态 =====
  const [view, setView] = useState<'list' | 'editor'>('list')
  const [templates, setTemplates] = useState<FlowTemplate[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [filterStatus, setFilterStatus] = useState('')
  const [keyword, setKeyword] = useState('')
  const [listLoading, setListLoading] = useState(false)
  const [reloadKey, setReloadKey] = useState(0)

  // ===== 编辑器状态 =====
  const [tree, setTree] = useState<FlowTree>(emptyTree)
  const [treeLoading, setTreeLoading] = useState(false)
  const [selected, setSelected] = useState(0)
  const [dirty, setDirty] = useState(false)
  const [saving, setSaving] = useState(false)
  const [valErrors, setValErrors] = useState<ValError[]>([])

  // ===== 新建 / 导入弹窗 =====
  const [newOpen, setNewOpen] = useState(false)
  const [newName, setNewName] = useState('')
  const [newDesc, setNewDesc] = useState('')
  const [newRootId, setNewRootId] = useState(0)
  const [newBusy, setNewBusy] = useState(false)
  const [importOpen, setImportOpen] = useState(false)
  const [importText, setImportText] = useState('')
  const [importBusy, setImportBusy] = useState(false)

  // ===== 对话模拟器 =====
  const [simOpen, setSimOpen] = useState(false)
  const [simMsgs, setSimMsgs] = useState<SimMsg[]>([])
  const [simInput, setSimInput] = useState('')
  const [simNodeKey, setSimNodeKey] = useState('')
  const [simBusy, setSimBusy] = useState(false)

  // 画布拖拽
  const canvasRef = useRef<HTMLDivElement | null>(null)
  const dragRef = useRef<{ index: number; dx: number; dy: number } | null>(null)

  // 画布视图：缩放与列表模式（节点多到 50~100 时用列表更快）
  const [zoom, setZoom] = useState(1)
  const zoomRef = useRef(1)
  zoomRef.current = zoom
  const [viewMode, setViewMode] = useState<'canvas' | 'list'>('canvas')

  /** 自动排列：按 node_seq 蛇形网格铺开，一行 5 个，相邻序号左右相连便于阅读 */
  const autoLayout = () => {
    const sorted = [...tree.nodes].sort((a, b) => a.node_seq - b.node_seq)
    const perRow = 5
    const dx = 230
    const dy = 170
    const pos = new Map<string, { x: number; y: number }>()
    sorted.forEach((n, i) => {
      const row = Math.floor(i / perRow)
      const col = i % perRow
      const x = (row % 2 === 0 ? col : perRow - 1 - col) * dx + 20
      pos.set(n.node_key, { x, y: row * dy + 20 })
    })
    setTree((prev) => ({
      ...prev,
      nodes: prev.nodes.map((n) => ({
        ...n,
        position_x: pos.get(n.node_key)?.x ?? n.position_x,
        position_y: pos.get(n.node_key)?.y ?? n.position_y,
      })),
    }))
    setDirty(true)
    message.success('已自动排列（按节点序号蛇形铺开）')
  }

  // ===== 模板列表加载 =====
  useEffect(() => {
    if (!flow) return
    let alive = true
    setListLoading(true)
    api
      .get<PageResult<FlowTemplate>>(
        `${flow}/templates${qs({ page, page_size: pageSize, status: filterStatus, keyword })}`,
      )
      .then((r) => {
        if (!alive) return
        setTemplates(r.items || [])
        setTotal(r.total || 0)
      })
      .catch((e: unknown) => {
        if (alive) message.error(`加载模板列表失败：${errText(e)}`)
      })
      .finally(() => {
        if (alive) setListLoading(false)
      })
    return () => {
      alive = false
    }
  }, [flow, page, pageSize, filterStatus, keyword, reloadKey, message])

  // 未保存改动时离开页面给出浏览器原生确认
  useEffect(() => {
    if (!dirty) return
    const onBeforeUnload = (e: BeforeUnloadEvent) => {
      e.preventDefault()
      e.returnValue = ''
    }
    window.addEventListener('beforeunload', onBeforeUnload)
    return () => window.removeEventListener('beforeunload', onBeforeUnload)
  }, [dirty])

  // 切换租户后旧树失效，直接回到列表，避免把 A 租户的节点写进 B 租户
  useEffect(() => {
    setView('list')
    setTree(emptyTree())
    setSelected(0)
    setDirty(false)
    setValErrors([])
  }, [tid])

  // ===== 从话术模板（scenario）进入：自动加载/创建对应流程图 =====
  useEffect(() => {
    if (!tid || !scenarioId) return
    let alive = true
    // 查询话术模板的 flow_template_id（走 PG CRUD 路径 /db/scenarios）
    api
      .get<{ flow_template_id?: number | null; name?: string; greeting?: string }>(`${tenantBase(tid)}/db/scenarios/${scenarioId}`)
      .then((sc) => {
        if (!alive) return
        const ftid = sc?.flow_template_id
        if (ftid) {
          // 已有流程图 → 直接打开
          void openEditor(ftid)
        } else {
          // 没有 → 自动创建一个最小合法流程图（1 个开场白节点）并关联
          message.info(`话术模板「${sc?.name || scenarioId}」还没有流程图，正在自动创建...`)
          const greetingText = sc?.greeting || '您好，请问有什么可以帮您？'
          const tree = {
            template: {
              name: `flow-${scenarioId}`,
              description: `话术模板 ${scenarioId} 的流程图`,
              entry_node: 'node_0',
              root_id: 0,
              status: 'draft',
              version: 1,
              globals_json: {},
            },
            nodes: [
              {
                node_key: 'node_0',
                node_seq: 0,
                name: '开场白',
                description: '客户接通后 AI 说的第一句话',
                node_type: 'tts_text',
                scene: 'unknown',
                mode: 'barge_in',
                b_interrupt: true,
                adjust_keyword: '',
                min_speak_ms: 0,
                min_pause_ms: 0,
                max_waiting_ms: 8000,
                max_recording_ms: 15000,
                gain: 1.0,
                retry: 1,
                action_json: { type: 'next' },
                fallback_json: {},
                position_x: 200,
                position_y: 200,
                disabled: false,
                contents: [
                  { seq: 0, ctype: 'tts_text', text: greetingText, audio_path: '', speech_rate: 1.0 },
                ],
                keys: [],
              },
            ],
          }
          api
            .post<FlowTree>(`${flow}/templates`, tree)
            .then((created) => {
              if (!alive) return
              const newId = created?.template?.template_id
              if (!newId) return
              // 把 flow_template_id 写回 scenarios（用 PATCH 避免全量覆盖清掉其他字段）
              api
                .patch(`${tenantBase(tid)}/db/scenarios/${scenarioId}`, { flow_template_id: newId })
                .then(() => {
                  if (alive) void openEditor(newId)
                })
                .catch(() => {
                  if (alive) message.warning('流程图已创建，但关联话术模板失败，请手动绑定')
                })
            })
            .catch((e: unknown) => {
              if (alive) message.error(`自动创建流程图失败：${errText(e)}`)
            })
        }
      })
      .catch((e: unknown) => {
        if (alive) message.error(`查询话术模板失败：${errText(e)}`)
      })
    return () => {
      alive = false
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [tid, scenarioId])

  const reloadList = () => setReloadKey((k) => k + 1)

  // ===== 打开编辑器 =====
  const openEditor = async (id: number) => {
    if (!flow) return
    setTreeLoading(true)
    try {
      const data = await api.get<FlowTree>(`${flow}/templates/${id}`)
      setTree(normalizeTree(data))
      setSelected(0)
      setDirty(false)
      setValErrors([])
      setView('editor')
    } catch (e: unknown) {
      message.error(`打开模板失败：${errText(e)}`)
    } finally {
      setTreeLoading(false)
    }
  }

  const backToList = () => {
    const doBack = () => {
      setView('list')
      setDirty(false)
      setValErrors([])
      setSelected(0)
      reloadList()
    }
    if (!dirty) {
      doBack()
      return
    }
    modal.confirm({
      title: '有未保存的改动',
      content: '确定离开编辑器？未保存的改动将丢失。',
      okText: '放弃改动并返回',
      cancelText: '继续编辑',
      okButtonProps: { danger: true },
      onOk: doBack,
    })
  }

  // ===== 新建模板 =====
  const createTemplate = async () => {
    if (!flow) return
    const name = newName.trim()
    if (!name) {
      message.warning('请填写模板名称')
      return
    }
    const inheriting = newRootId > 0
    const nodes = inheriting
      ? []
      : [
          makeNode('node_0', 0, '开场白', '您好，我是智能客服，请问有什么可以帮您？', 'next'),
          makeNode('node_1', 1, '结束语', '感谢您的来电，再见。', 'hangup'),
        ]
    if (!inheriting && nodes[0]) {
      nodes[0].keys = [{ match_re: '再见|拜拜|挂断', goto_key: 'node_1', weight: 0 }]
    }
    const body: FlowTree = {
      template: {
        name,
        description: newDesc,
        status: 'draft',
        version: 1,
        entry_node: inheriting ? '' : 'node_0',
        root_id: newRootId,
        node_count: nodes.length,
        globals_json: {},
      },
      nodes,
    }
    setNewBusy(true)
    try {
      const saved = await api.post<FlowTree>(`${flow}/templates`, body)
      setNewOpen(false)
      setNewName('')
      setNewDesc('')
      setNewRootId(0)
      reloadList()
      message.success(inheriting ? '已创建继承模板' : '模板已创建')
      const id = saved?.template?.template_id
      if (id) await openEditor(id)
    } catch (e: unknown) {
      message.error(`创建失败：${errText(e)}`)
    } finally {
      setNewBusy(false)
    }
  }

  // ===== 复制 / 删除 =====
  const cloneTemplate = async (t: FlowTemplate) => {
    if (!flow || !t.template_id) return
    try {
      const r = await api.post<FlowTemplate>(`${flow}/templates/${t.template_id}/clone`)
      message.success(`已复制为 ${r?.name || '新模板'}`)
      reloadList()
    } catch (e: unknown) {
      message.error(`复制失败：${errText(e)}`)
    }
  }

  const removeTemplate = (t: FlowTemplate) => {
    if (!flow || !t.template_id) return
    modal.confirm({
      title: '删除话术模板',
      content: `确认删除话术「${t.name}」？删除后不可恢复。`,
      okText: '删除',
      cancelText: '取消',
      okButtonProps: { danger: true },
      onOk: async () => {
        try {
          await api.del(`${flow}/templates/${t.template_id}`)
          message.success('已删除')
          reloadList()
        } catch (e: unknown) {
          message.error(`删除失败：${errText(e)}`)
        }
      },
    })
  }

  // ===== 导出 YAML =====
  const exportYaml = async (t: FlowTemplate, mode: 'raw' | 'runtime') => {
    if (!flow || !t.template_id) {
      message.warning('请先保存模板')
      return
    }
    const runtime = mode === 'runtime'
    try {
      const text = await api.get<string>(
        `${flow}/templates/${t.template_id}/export${runtime ? '' : '?raw=1'}`,
      )
      downloadText(`${t.name || 'flow'}${runtime ? '.runtime.yaml' : '.yaml'}`, String(text ?? ''))
      message.success(runtime ? '已导出运行时 YAML（可用于 ai_agent --flow）' : '已导出（可再导入）')
    } catch (e: unknown) {
      message.error(`导出失败：${errText(e)}`)
    }
  }

  // ===== 导入 YAML =====
  const doImport = async (text: string) => {
    if (!flow) return
    if (!text.trim()) {
      message.warning('请粘贴或选择 YAML 内容')
      return
    }
    setImportBusy(true)
    try {
      const token = getToken()
      const headers: Record<string, string> = { 'Content-Type': 'application/x-yaml' }
      if (token) headers.Authorization = `Bearer ${token}`
      const res = await fetch(`${flow}/import`, { method: 'POST', headers, body: text })
      const data = (await res.json().catch(() => null)) as { name?: string; error?: string; message?: string } | null
      if (!res.ok) throw new Error(data?.error || data?.message || `HTTP ${res.status}`)
      message.success(`导入成功：${data?.name || '新模板'}`)
      setImportOpen(false)
      setImportText('')
      reloadList()
    } catch (e: unknown) {
      message.error(`导入失败：${errText(e)}`)
    } finally {
      setImportBusy(false)
    }
  }

  const importFromFile = async (file: File) => {
    try {
      const text = await file.text()
      setImportText(text)
      setImportOpen(true)
    } catch (e: unknown) {
      message.error(`读取文件失败：${errText(e)}`)
    }
  }

  // ===== 保存 / 校验 / 发布 =====
  const saveDraft = async (): Promise<boolean> => {
    if (!flow) return false
    const id = tree.template.template_id
    setSaving(true)
    try {
      const body: FlowTree = { template: tree.template, nodes: tree.nodes }
      const saved = id
        ? await api.put<FlowTree>(`${flow}/templates/${id}`, body)
        : await api.post<FlowTree>(`${flow}/templates`, body)
      setTree(normalizeTree(saved))
      setDirty(false)
      setValErrors([])
      message.success('已保存草稿')
      reloadList()
      return true
    } catch (e: unknown) {
      message.error(`保存失败：${errText(e)}`)
      return false
    } finally {
      setSaving(false)
    }
  }

  const validateTree = async () => {
    if (!flow) return
    const id = tree.template.template_id
    if (!id) {
      message.warning('请先保存模板')
      return
    }
    if (dirty) {
      const ok = await saveDraft()
      if (!ok) return
    }
    try {
      const r = await api.post<{ ok?: boolean; errors?: ValError[] }>(`${flow}/templates/${id}/validate`)
      setValErrors(r?.errors || [])
      if (r?.ok) message.success('校验通过')
      else message.warning('校验未通过，请查看顶部提示')
    } catch (e: unknown) {
      message.error(`校验失败：${errText(e)}`)
    }
  }

  const publishCurrent = async () => {
    if (!flow) return
    const id = tree.template.template_id
    if (!id) {
      message.warning('请先保存模板')
      return
    }
    if (dirty) {
      const ok = await saveDraft()
      if (!ok) return
    }
    try {
      const res = await api.post<{ warnings?: { code: string; message: string }[] }>(
        `${flow}/templates/${id}/publish`,
      )
      if (res?.warnings?.length) {
        message.warning(`已发布，但有 ${res.warnings.length} 条提醒：${res.warnings[0].message}`)
      } else {
        message.success('已发布')
      }
      await openEditor(id)
    } catch (e: unknown) {
      message.error(`发布失败：${errText(e)}`)
    }
  }

  const publishFromList = async (t: FlowTemplate) => {
    if (!flow || !t.template_id) return
    try {
      const res = await api.post<{ warnings?: { code: string; message: string }[] }>(
        `${flow}/templates/${t.template_id}/publish`,
      )
      if (res?.warnings?.length) {
        message.warning(`已发布，但有 ${res.warnings.length} 条提醒：${res.warnings[0].message}`)
      } else {
        message.success('已发布')
      }
      reloadList()
    } catch (e: unknown) {
      message.error(`发布失败：${errText(e)}`)
    }
  }

  // ===== 对话模拟器 =====
  const resetSim = async () => {
    if (!flow) return
    const id = tree.template.template_id
    if (!id) return
    setSimMsgs([])
    setSimInput('')
    setSimNodeKey('')
    setSimBusy(true)
    try {
      const r = await api.post<SimResult>(`${flow}/templates/${id}/simulate`, { input: '', node_key: '' })
      setSimNodeKey(r?.to || '')
      if (r?.say) {
        setSimMsgs([
          {
            role: 'ai',
            text: r.say,
            meta: `节点 ${r.to || '-'}${r.intent && r.intent !== 'unknown' ? ` · 意向 ${r.intent}` : ''}`,
          },
        ])
      }
    } catch (e: unknown) {
      message.error(`模拟失败：${errText(e)}`)
    } finally {
      setSimBusy(false)
    }
  }

  const openSim = async () => {
    if (dirty) {
      const ok = await saveDraft()
      if (!ok) return
    }
    if (!tree.template.template_id) {
      message.warning('请先保存模板')
      return
    }
    setSimOpen(true)
    await resetSim()
  }

  const simSend = async () => {
    const text = simInput.trim()
    if (!text || !flow) return
    const id = tree.template.template_id
    if (!id) {
      message.warning('请先保存模板')
      return
    }
    setSimMsgs((prev) => [...prev, { role: 'user', text }])
    setSimInput('')
    setSimBusy(true)
    try {
      const r = await api.post<SimResult>(`${flow}/templates/${id}/simulate`, { input: text, node_key: simNodeKey })
      setSimNodeKey(r?.to || simNodeKey)
      if (r?.say) {
        const meta = `${r.matched ? `命中 "${r.keyword || ''}"` : '未命中'} · ${r.from || '-'} → ${r.to || '-'}${
          r.action ? ` · 动作 ${r.action}` : ''
        }`
        setSimMsgs((prev) => [...prev, { role: 'ai', text: r.say as string, meta }])
      }
    } catch (e: unknown) {
      message.error(`模拟失败：${errText(e)}`)
    } finally {
      setSimBusy(false)
    }
  }

  // ===== 节点编辑 =====
  const cur = tree.nodes[selected] || null
  const ro = !!cur?.inherited

  const patchNodeAt = (index: number, patch: Partial<FlowNode>) => {
    setTree((prev) => {
      const nodes = prev.nodes.slice()
      const target = nodes[index]
      if (!target) return prev
      nodes[index] = { ...target, ...patch }
      return { ...prev, nodes }
    })
    setDirty(true)
  }

  const patchNode = (patch: Partial<FlowNode>) => patchNodeAt(selected, patch)

  const patchTemplate = (patch: Partial<FlowTemplate>) => {
    setTree((prev) => ({ ...prev, template: { ...prev.template, ...patch } }))
    setDirty(true)
  }

  const patchAction = (patch: Partial<FlowAction>) => {
    if (!cur) return
    patchNode({ action_json: { ...cur.action_json, ...patch } })
  }

  const patchFallback = (patch: Partial<FlowFallback>) => {
    if (!cur) return
    patchNode({ fallback_json: { ...cur.fallback_json, ...patch } })
  }

  const patchContent = (index: number, patch: Partial<FlowContent>) => {
    if (!cur) return
    patchNode({ contents: cur.contents.map((c, i) => (i === index ? { ...c, ...patch } : c)) })
  }

  const patchKey = (index: number, patch: Partial<FlowKey>) => {
    if (!cur) return
    patchNode({ keys: cur.keys.map((k, i) => (i === index ? { ...k, ...patch } : k)) })
  }

  const addContent = () => {
    if (!cur) return
    patchNode({
      contents: [...cur.contents, { seq: cur.contents.length + 1, ctype: 'tts_text', text: '', audio_path: '', speech_rate: 1 }],
    })
  }

  const delContent = (index: number) => {
    if (!cur) return
    patchNode({ contents: cur.contents.filter((_, i) => i !== index) })
  }

  const addKey = () => {
    if (!cur) return
    const target = tree.nodes.find((n) => n.node_key !== cur.node_key) || tree.nodes[0]
    patchNode({ keys: [...cur.keys, { match_re: '', goto_key: target ? target.node_key : 'node_0', weight: 0 }] })
  }

  const delKey = (index: number) => {
    if (!cur) return
    patchNode({ keys: cur.keys.filter((_, i) => i !== index) })
  }

  const nextNodeKey = () => {
    let max = -1
    tree.nodes.forEach((n) => {
      const m = /^node_(\d+)$/.exec(n.node_key)
      if (m) max = Math.max(max, Number.parseInt(m[1] || '0', 10))
    })
    return `node_${max + 1}`
  }

  const addNode = () => {
    const seq = tree.nodes.length
    const node = makeNode(nextNodeKey(), seq, '新节点', '', 'next')
    setTree((prev) => ({ ...prev, nodes: [...prev.nodes, node] }))
    setSelected(seq)
    setDirty(true)
  }

  /** 复制节点：生成同层级（node_seq 相同）的兄弟节点，位置右移，便于「差不多的话术」快速铺开 */
  const copyNode = (index: number) => {
    const src = tree.nodes[index]
    if (!src) return
    let suffix = 2
    let key = `${src.node_key}_copy`
    const existing = new Set(tree.nodes.map((n) => n.node_key))
    while (existing.has(key)) {
      key = `${src.node_key}_copy${suffix++}`
    }
    const copy: FlowNode = {
      ...src,
      node_key: key,
      name: `${src.name || src.node_key} 副本`,
      // 紧挨原节点插入（同一父节点下的兄弟节点）
      node_seq: src.node_seq + 1,
      position_x: src.position_x + 240,
      position_y: src.position_y + 20,
      inherited: false,
      contents: src.contents.map((c, i) => ({ ...c, seq: i + 1 })),
      keys: src.keys.map((k) => ({ ...k })),
      action_json: { ...src.action_json },
      fallback_json: { ...src.fallback_json },
    }
    const nodes = tree.nodes.map((n) => (n.node_seq > src.node_seq ? { ...n, node_seq: n.node_seq + 1 } : n))
    setTree((prev) => ({ ...prev, nodes: [...nodes, copy] }))
    setSelected(nodes.length)
    setDirty(true)
    message.success(`已复制为 ${key}（同级节点）`)
  }

  const delNode = (index: number) => {
    const node = tree.nodes[index]
    if (!node) return
    modal.confirm({
      title: '删除节点',
      content: `删除节点 ${node.node_key}？指向它的连线将失效。`,
      okText: '删除',
      cancelText: '取消',
      okButtonProps: { danger: true },
      onOk: () => {
        setTree((prev) => ({ ...prev, nodes: prev.nodes.filter((_, i) => i !== index) }))
        setSelected((i) => (i >= index ? Math.max(0, i - 1) : i))
        setDirty(true)
      },
    })
  }

  // ===== 音频上传 =====
  const uploadAudio = async (file: File, index: number) => {
    if (!flow) return
    const form = new FormData()
    form.append('file', file)
    try {
      const token = getToken()
      const headers: Record<string, string> = {}
      if (token) headers.Authorization = `Bearer ${token}`
      const res = await fetch(`${flow}/upload`, { method: 'POST', headers, body: form })
      const data = (await res.json().catch(() => null)) as { path?: string; url?: string; error?: string } | null
      if (!res.ok) throw new Error(data?.error || `HTTP ${res.status}`)
      const path = data?.path || data?.url || ''
      if (!path) throw new Error('上传成功但未返回文件路径')
      patchContent(index, { ctype: 'audio_file', audio_path: path })
      message.success('音频已上传')
    } catch (e: unknown) {
      message.error(`上传失败：${errText(e)}`)
    }
  }

  // ===== 画布拖拽 =====
  // ===== 拉线建立关系（状态需先于画布事件处理器声明）=====
  /** 正在拉线的源节点 key；null 表示未在拉线 */
  const [linkFrom, setLinkFrom] = useState<string | null>(null)
  const linkFromRef = useRef<string | null>(null)
  /** 拉线光标位置（画布坐标） */
  const [linkPos, setLinkPos] = useState<{ x: number; y: number } | null>(null)
  /** 落点确认弹窗 */
  const [linkPick, setLinkPick] = useState<{ from: string; to: string } | null>(null)
  const [linkType, setLinkType] = useState<'goto' | 'fallback' | 'silence' | 'key'>('goto')
  const [linkKeyRe, setLinkKeyRe] = useState('')

  // ===== 关键词批量配置 =====
  const [kwOpen, setKwOpen] = useState(false)
  const [kwText, setKwText] = useState('')
  const [kwTarget, setKwTarget] = useState('')
  const [kwMode, setKwMode] = useState<'append' | 'replace'>('append')
  const [kwSplit, setKwSplit] = useState(true)
  const [kwExpanded, setKwExpanded] = useState(false)
  const kwParsed = useMemo(() => parseKeywordText(kwText, kwTarget, kwSplit), [kwText, kwTarget, kwSplit])

  const openBulk = () => {
    const first = tree.nodes.find((n) => n.node_key !== tree.nodes[selected]?.node_key)
    setKwTarget(first?.node_key || '')
    setKwText('')
    setKwMode('append')
    setKwOpen(true)
  }

  const handleKwFile = (e: ReactChangeEvent<HTMLInputElement>) => {
    const f = e.target.files?.[0]
    if (!f) return
    const reader = new FileReader()
    reader.onload = () => setKwText(String(reader.result || ''))
    reader.readAsText(f)
    e.target.value = ''
  }

  const applyBulk = () => {
    if (!cur) return
    if (!kwParsed.rows.length) {
      message.warning('没有解析到有效关键词，请检查格式')
      return
    }
    const base = kwMode === 'replace' ? [] : cur.keys
    const seen = new Set(base.map((k) => `${k.match_re}|${k.goto_key}`))
    const merged = [...base]
    kwParsed.rows.forEach((r) => {
      const k = `${r.re}|${r.target}`
      if (seen.has(k)) return
      seen.add(k)
      merged.push({ match_re: r.re, goto_key: r.target, weight: 0 })
    })
    patchNode({ keys: merged })
    message.success(`已写入 ${merged.length - base.length} 条，当前该节点共 ${merged.length} 条关键词`)
    setKwOpen(false)
    setKwText('')
  }

  const onCardMouseDown = (e: ReactMouseEvent<HTMLDivElement>, index: number) => {
    const node = tree.nodes[index]
    const el = canvasRef.current
    if (!node || !el) return
    e.preventDefault()
    setSelected(index)
    const rect = el.getBoundingClientRect()
    const cx = (e.clientX - rect.left + el.scrollLeft) / zoomRef.current
    const cy = (e.clientY - rect.top + el.scrollTop) / zoomRef.current
    dragRef.current = { index, dx: cx - node.position_x, dy: cy - node.position_y }
  }

  const onCanvasMouseMove = (e: ReactMouseEvent<HTMLDivElement>) => {
    const el = canvasRef.current
    if (!el) return
    const rect = el.getBoundingClientRect()
    const cx = (e.clientX - rect.left + el.scrollLeft) / zoomRef.current
    const cy = (e.clientY - rect.top + el.scrollTop) / zoomRef.current
    // 拉线中：实时更新虚线终点
    if (linkFromRef.current) {
      setLinkPos({ x: cx, y: cy })
    }
    const drag = dragRef.current
    if (!drag) return
    const node = tree.nodes[drag.index]
    if (!node) {
      dragRef.current = null
      return
    }
    patchNodeAt(drag.index, {
      position_x: Math.max(0, Math.round(cx - drag.dx)),
      position_y: Math.max(0, Math.round(cy - drag.dy)),
    })
  }

  const endDrag = () => {
    dragRef.current = null
  }

  // ===== 拉线建立关系 =====
  const beginLink = (e: ReactMouseEvent<HTMLElement>, nodeKey: string) => {
    e.stopPropagation()
    e.preventDefault()
    setLinkFrom(nodeKey)
    linkFromRef.current = nodeKey
    setLinkPos(null)
  }

  const finishLink = (e: ReactMouseEvent, toKey: string) => {
    e.stopPropagation()
    const from = linkFromRef.current
    if (from && from !== toKey) {
      setLinkPick({ from, to: toKey })
    }
    setLinkFrom(null)
    linkFromRef.current = null
    setLinkPos(null)
  }

  const cancelLink = () => {
    setLinkFrom(null)
    linkFromRef.current = null
    setLinkPos(null)
  }

  /** 写回关系：goto / 不匹配 / 静音 / 关键词 */
  const applyLink = () => {
    if (!linkPick) return
    const { from, to } = linkPick
    setTree((prev) => ({
      ...prev,
      nodes: prev.nodes.map((n) => {
        if (n.node_key !== from) return n
        if (linkType === 'goto') return { ...n, action_json: { ...n.action_json, type: 'goto', target: to } }
        if (linkType === 'fallback') return { ...n, fallback_json: { ...n.fallback_json, after: to } }
        if (linkType === 'silence') return { ...n, fallback_json: { ...n.fallback_json, silence: to } }
        return { ...n, keys: [...n.keys, { match_re: linkKeyRe || '', goto_key: to, weight: 0 }] }
      }),
    }))
    setDirty(true)
    message.success('已建立节点关系')
    setLinkPick(null)
    setLinkKeyRe('')
    setLinkType('goto')
  }

  /** 在指定节点后插入新节点（seq 顺延），返回新节点 key */
  const insertAfter = (index: number, opts: { name: string; below: boolean }) => {
    const src = tree.nodes[index]
    if (!src) return ''
    const key = nextNodeKey()
    const node = makeNode(key, src.node_seq + 1, opts.name, '', 'next')
    node.position_x = opts.below ? src.position_x : src.position_x + 240
    node.position_y = opts.below ? src.position_y + 150 : src.position_y + 20
    const nodes = tree.nodes.map((n) => (n.node_seq > src.node_seq ? { ...n, node_seq: n.node_seq + 1 } : n))
    setTree((prev) => ({ ...prev, nodes: [...nodes, node] }))
    setSelected(nodes.length)
    setDirty(true)
    return key
  }

  /** 添加下级节点：插在其后，并把当前节点动作设为跳转到新节点 */
  const addChildNode = (index: number) => {
    const src = tree.nodes[index]
    if (!src) return
    const key = insertAfter(index, { name: `${src.name || src.node_key} 下级`, below: true })
    if (!key) return
    setTree((prev) => ({
      ...prev,
      nodes: prev.nodes.map((n) =>
        n.node_key === src.node_key ? { ...n, action_json: { ...n.action_json, type: 'goto', target: key } } : n,
      ),
    }))
    message.success(`已添加下级节点 ${key}`)
  }

  /** 添加同级节点：插在其后但不改变当前节点动作 */
  const addSiblingNode = (index: number) => {
    const src = tree.nodes[index]
    if (!src) return
    const key = insertAfter(index, { name: `${src.name || src.node_key} 同级`, below: false })
    if (key) message.success(`已添加同级节点 ${key}`)
  }

  /** 节点悬浮/右键菜单 */
  const nodeMenuItems = (n: FlowNode) => {
    const others = tree.nodes.filter((x) => x.node_key !== n.node_key)
    const mk = (prefix: string) =>
      others.map((x) => ({ key: `${prefix}:${x.node_key}`, label: `${x.node_key} · ${x.name || ''}` }))
    return [
      { key: 'add-child', label: '添加下级节点' },
      { key: 'add-sibling', label: '添加同级节点' },
      { key: 'copy', label: '复制节点' },
      { type: 'divider' as const },
      { key: 'goto', label: '设为跳转目标', children: mk('goto'), disabled: !others.length },
      { key: 'silence', label: '设为静音去向', children: mk('silence'), disabled: !others.length },
      { key: 'mismatch', label: '设为不匹配去向', children: mk('mismatch'), disabled: !others.length },
      { type: 'divider' as const },
      { key: 'delete', label: '删除节点', danger: true },
    ]
  }

  const onNodeMenuClick = (key: string, n: FlowNode) => {
    const idx = tree.nodes.findIndex((x) => x.node_key === n.node_key)
    if (idx < 0) return
    if (key === 'add-child') return addChildNode(idx)
    if (key === 'add-sibling') return addSiblingNode(idx)
    if (key === 'copy') return copyNode(idx)
    if (key === 'delete') return delNode(idx)
    // 形如 goto:t:node_2 —— 取最后一段为目标节点
    const parts = key.split(':')
    const target = parts[parts.length - 1]
    if (!target) return
    setTree((prev) => ({
      ...prev,
      nodes: prev.nodes.map((x) => {
        if (x.node_key !== n.node_key) return x
        if (parts[0] === 'goto') return { ...x, action_json: { ...x.action_json, type: 'goto', target } }
        if (parts[0] === 'silence') return { ...x, fallback_json: { ...x.fallback_json, silence: target } }
        if (parts[0] === 'mismatch') return { ...x, fallback_json: { ...x.fallback_json, after: target } }
        return x
      }),
    }))
    setDirty(true)
  }

  // 画布尺寸与连线
  const canvasW = useMemo(() => tree.nodes.reduce((w, n) => Math.max(w, n.position_x + 240), 900), [tree.nodes])
  const canvasH = useMemo(() => tree.nodes.reduce((h, n) => Math.max(h, n.position_y + 160), 600), [tree.nodes])
  const links = useMemo(() => {
    const byKey = new Map<string, FlowNode>()
    tree.nodes.forEach((n) => byKey.set(n.node_key, n))
    type Edge = { from: FlowNode; to: FlowNode; label: string; kind: 'key' | 'action' | 'fallback' | 'silence' }
    const edges: Edge[] = []
    const seen = new Set<string>()
    const addEdge = (from: FlowNode, to: FlowNode, label: string, kind: Edge['kind']) => {
      if (!from || !to || from.node_key === to.node_key) return
      const sig = `${from.node_key}>${to.node_key}|${kind}|${label}`
      if (seen.has(sig)) return
      seen.add(sig)
      edges.push({ from, to, label, kind })
    }
    tree.nodes.forEach((n) => {
      // 1) 关键词路由边（实线）：同一目标只画一条线，标注匹配条数，避免几万关键词把 SVG 撑爆
      const grouped = new Map<string, string[]>()
      n.keys.forEach((k) => {
        if (!byKey.get(k.goto_key)) return
        const arr = grouped.get(k.goto_key) || []
        arr.push(k.match_re || '')
        grouped.set(k.goto_key, arr)
      })
      grouped.forEach((res, target) => {
        const to = byKey.get(target)
        if (!to) return
        addEdge(n, to, res.length > 1 ? `匹配 ${res.length} 条` : res[0] || '', 'key')
      })
      // 2) 默认动作边（虚线）：next = 按 node_seq 顺序的下一节点；goto = 显式目标
      const at = n.action_json?.type
      let actionTarget = ''
      if (at === 'next') {
        const nextNode = tree.nodes
          .filter((x) => x.node_seq > n.node_seq)
          .sort((a, b) => a.node_seq - b.node_seq)[0]
        actionTarget = nextNode?.node_key || ''
      } else if (at === 'goto') {
        actionTarget = n.action_json?.target || ''
      }
      if (actionTarget) {
        const to = byKey.get(actionTarget)
        if (to) addEdge(n, to, at === 'next' ? '顺序' : '跳转', 'action')
      }
      // 3) 兜底边（虚线）：多次未命中后去 fallback.after
      const after = n.fallback_json?.after
      if (after) {
        const to = byKey.get(after)
        if (to) addEdge(n, to, '不匹配', 'fallback')
      }
      // 4) 静音边（紫色虚线）：客户长时间不说话时去 fallback.silence
      const sil = n.fallback_json?.silence
      if (sil) {
        const to = byKey.get(sil)
        if (to) addEdge(n, to, '静音', 'silence')
      }
    })
    // 同一对节点存在多条关系（如「跳转 + 关键词」或去回双向）时，左右错开 36px，避免完全重叠
    const pairCount = new Map<string, number>()
    edges.forEach((e) => {
      const k = `${e.from.node_key}>${e.to.node_key}`
      pairCount.set(k, (pairCount.get(k) || 0) + 1)
    })
    const pairIdx = new Map<string, number>()
    return edges.map((e, i) => {
      const k = `${e.from.node_key}>${e.to.node_key}`
      const total = pairCount.get(k) || 1
      const idx = pairIdx.get(k) || 0
      pairIdx.set(k, idx + 1)
      const offset = total > 1 ? (idx - (total - 1) / 2) * 36 : 0
      const x1 = e.from.position_x + 95 + offset
      const y1 = e.from.position_y + 70
      const x2 = e.to.position_x + 95 + offset
      const y2 = e.to.position_y
      const my = (y1 + y2) / 2
      return {
        key: `${i}-${e.kind}`,
        d: `M${x1},${y1} C${x1},${my} ${x2},${my} ${x2},${y2}`,
        mx: (x1 + x2) / 2,
        my: my - 3,
        label: e.label,
        kind: e.kind,
      }
    })
  }, [tree.nodes])

  const nodeOptions = tree.nodes.map((n) => ({ value: n.node_key, label: `${n.node_key} · ${n.name || ''}` }))

  // 后端列表接口当前只支持状态筛选；关键字同时作为查询参数下发并做一次本地兜底过滤
  const visibleTemplates = useMemo(() => {
    const kw = keyword.trim().toLowerCase()
    if (!kw) return templates
    return templates.filter((t) => `${t.name}${t.description}`.toLowerCase().includes(kw))
  }, [templates, keyword])

  const tagStyle = { marginInlineEnd: 0, fontSize: 11, lineHeight: '16px' }

  const columns: TableProps<FlowTemplate>['columns'] = [
    {
      title: '模板名称',
      dataIndex: 'name',
      render: (_: unknown, t: FlowTemplate) => (
        <Space direction="vertical" size={0}>
          <Button
            type="link"
            style={{ padding: 0, height: 'auto', fontWeight: 500 }}
            onClick={() => {
              if (t.template_id) void openEditor(t.template_id)
            }}
          >
            {t.name}
          </Button>
          {t.description ? (
            <Text type="secondary" style={{ fontSize: 12 }}>
              {t.description}
            </Text>
          ) : null}
        </Space>
      ),
    },
    {
      title: '状态',
      dataIndex: 'status',
      width: 90,
      render: (v: string) => <Tag color={STATUS_COLOR[v] || 'default'}>{STATUS_LABEL[v] || v || '草稿'}</Tag>,
    },
    { title: '版本', dataIndex: 'version', width: 70, align: 'center', render: (v: number) => `v${v || 1}` },
    { title: '节点数', dataIndex: 'node_count', width: 80, align: 'center', render: (v: number) => v || 0 },
    {
      title: '入口节点',
      dataIndex: 'entry_node',
      width: 110,
      render: (v: string) => <Text type="secondary" style={{ fontSize: 12 }}>{v || '-'}</Text>,
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (v: string) => (
        <Text type="secondary" style={{ fontSize: 12 }}>
          {fmtTime(v)}
        </Text>
      ),
    },
    {
      title: '操作',
      width: 300,
      align: 'right',
      render: (_: unknown, t: FlowTemplate) => (
        <Space size={0} wrap>
          <Button
            type="link"
            size="small"
            icon={<EditOutlined />}
            onClick={() => {
              if (t.template_id) void openEditor(t.template_id)
            }}
          >
            编辑
          </Button>
          <Button type="link" size="small" icon={<CopyOutlined />} onClick={() => void cloneTemplate(t)}>
            复制
          </Button>
          <Button type="link" size="small" icon={<ExportOutlined />} onClick={() => void exportYaml(t, 'raw')}>
            导出
          </Button>
          <Button
            type="link"
            size="small"
            icon={<CheckCircleOutlined />}
            disabled={t.status === 'published'}
            onClick={() => void publishFromList(t)}
          >
            发布
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => removeTemplate(t)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  // ===== 列表视图 =====
  if (view === 'list') {
    return (
      <>
        <Card
          size="small"
          title={
            <Space size={8}>
              <span>话术模板</span>
              <Tag color="blue">共 {total} 个</Tag>
            </Space>
          }
          extra={
            <Space wrap size={6}>
              <Select
                size="small"
                style={{ width: 110 }}
                value={filterStatus}
                onChange={(v: string) => {
                  setFilterStatus(v)
                  setPage(1)
                }}
                options={[
                  { value: '', label: '全部状态' },
                  { value: 'draft', label: '草稿' },
                  { value: 'published', label: '已发布' },
                  { value: 'archived', label: '已归档' },
                ]}
              />
              <Input.Search
                size="small"
                allowClear
                placeholder="搜索模板名称"
                style={{ width: 180 }}
                onSearch={(v: string) => {
                  setKeyword(v.trim())
                  setPage(1)
                }}
              />
              <Upload
                accept=".yaml,.yml"
                showUploadList={false}
                beforeUpload={(file) => {
                  void importFromFile(file)
                  return false
                }}
              >
                <Button size="small" icon={<ImportOutlined />}>
                  导入 YAML
                </Button>
              </Upload>
              <Button size="small" icon={<ReloadOutlined />} onClick={reloadList}>
                刷新
              </Button>
              <Button size="small" type="primary" icon={<PlusOutlined />} onClick={() => setNewOpen(true)}>
                新建模板
              </Button>
            </Space>
          }
        >
          <Table<FlowTemplate>
            size="small"
            rowKey={(r) => String(r.template_id ?? `${r.name}-${r.version}`)}
            columns={columns}
            dataSource={visibleTemplates}
            loading={listLoading}
            scroll={{ x: 940 }}
            pagination={{
              current: page,
              pageSize,
              total,
              size: 'small',
              showSizeChanger: true,
              pageSizeOptions: [10, 20, 50, 100],
              showTotal: (n) => `共 ${n} 条`,
              onChange: (p: number, ps: number) => {
                setPage(p)
                setPageSize(ps)
              },
            }}
            locale={{ emptyText: <Empty description="暂无话术模板，点击右上角「新建模板」开始" /> }}
          />
        </Card>

        <Modal
          title="新建话术模板"
          open={newOpen}
          onCancel={() => setNewOpen(false)}
          onOk={() => void createTemplate()}
          okText="创建"
          cancelText="取消"
          confirmLoading={newBusy}
          okButtonProps={{ disabled: !newName.trim() }}
        >
          <Field label="模板名称 *">
            <Input value={newName} onChange={(e) => setNewName(e.target.value)} placeholder="如：客服主流程" />
          </Field>
          <Field label="描述">
            <Input value={newDesc} onChange={(e) => setNewDesc(e.target.value)} placeholder="用途说明（可选）" />
          </Field>
          <Field label="继承父模板（可选）" hint="继承后子模板可覆盖父模板节点；未覆盖的节点以只读方式显示">
            <Select
              style={{ width: '100%' }}
              value={newRootId}
              onChange={(v: number) => setNewRootId(v)}
              options={[
                { value: 0, label: '不继承（独立模板）' },
                ...templates
                  .filter((t) => !!t.template_id)
                  .map((t) => ({ value: t.template_id as number, label: t.name })),
              ]}
            />
          </Field>
        </Modal>

        <Modal
          title="导入 YAML"
          open={importOpen}
          onCancel={() => setImportOpen(false)}
          onOk={() => void doImport(importText)}
          okText="导入"
          cancelText="取消"
          confirmLoading={importBusy}
          width={640}
        >
          <Space direction="vertical" size={8} style={{ width: '100%' }}>
            <Upload
              accept=".yaml,.yml"
              showUploadList={false}
              beforeUpload={(file) => {
                void importFromFile(file)
                return false
              }}
            >
              <Button size="small" icon={<CloudUploadOutlined />}>
                选择 .yaml 文件
              </Button>
            </Upload>
            <Input.TextArea
              rows={14}
              value={importText}
              onChange={(e) => setImportText(e.target.value)}
              placeholder="粘贴 YAML 内容…"
              style={{ fontFamily: 'ui-monospace, Consolas, monospace', fontSize: 12 }}
            />
          </Space>
        </Modal>
      </>
    )
  }

  // ===== 编辑器视图 =====
  return (
    <div style={{ display: 'flex', flexDirection: 'column', gap: 8, height: 'calc(100vh - 88px)', minHeight: 520 }}>
      {/* 顶部工具栏 */}
      <Card size="small" styles={{ body: { padding: 8 } }}>
        <Space wrap size={6}>
          <Button size="small" onClick={backToList}>
            ← 返回
          </Button>
          <Text strong>{tree.template.name || '(未命名)'}</Text>
          <Tag color={STATUS_COLOR[tree.template.status] || 'default'}>
            {STATUS_LABEL[tree.template.status] || tree.template.status || '草稿'}
          </Tag>
          <Text type="secondary" style={{ fontSize: 12 }}>
            v{tree.template.version || 1} · {tree.nodes.length} 节点
          </Text>
          {dirty ? <Tag color="gold">● 未保存</Tag> : null}
          <Button size="small" icon={<SaveOutlined />} loading={saving} onClick={() => void saveDraft()}>
            保存草稿
          </Button>
          <Button size="small" icon={<CheckCircleOutlined />} onClick={() => void validateTree()}>
            校验
          </Button>
          <Button size="small" type="primary" ghost icon={<PlayCircleOutlined />} onClick={() => void openSim()}>
            试运行
          </Button>
          <Button size="small" type="primary" onClick={() => void publishCurrent()}>
            发布
          </Button>
          <Button size="small" icon={<ExportOutlined />} onClick={() => void exportYaml(tree.template, 'raw')}>
            导出(可再导入)
          </Button>
          <Button size="small" icon={<DownloadOutlined />} onClick={() => void exportYaml(tree.template, 'runtime')}>
            导出运行时
          </Button>
        </Space>
      </Card>

      {/* 校验结果 */}
      {valErrors.length > 0 ? (
        <Alert
          type="warning"
          showIcon
          closable
          onClose={() => setValErrors([])}
          message={`校验结果（${valErrors.length} 条）`}
          description={
            <div style={{ maxHeight: 96, overflowY: 'auto', fontSize: 12 }}>
              {valErrors.map((e, i) => (
                <div key={`${e.code}-${i}`} style={{ display: 'flex', gap: 8, alignItems: 'center' }}>
                  <Tag color={e.level === 'ERROR' ? 'red' : 'orange'} style={tagStyle}>
                    {e.level}
                  </Tag>
                  <span style={{ fontFamily: 'ui-monospace, Consolas, monospace', color: '#64748b' }}>{e.code}</span>
                  {e.node_key ? <span style={{ color: '#64748b' }}>[{e.node_key}]</span> : null}
                  <span>{e.message}</span>
                </div>
              ))}
            </div>
          }
        />
      ) : null}

      <div style={{ display: 'flex', gap: 8, flex: 1, minHeight: 0 }}>
        {/* 左：节点树 + 全局配置 */}
        <Card
          size="small"
          style={{ flex: '0 0 232px', width: 232, height: '100%', overflow: 'hidden' }}
          styles={{ body: { padding: 8, height: '100%', display: 'flex', flexDirection: 'column', overflow: 'hidden' } }}
        >
          <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center', marginBottom: 4 }}>
            <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
              节点树
            </Text>
            <Button type="link" size="small" icon={<PlusOutlined />} onClick={addNode}>
              节点
            </Button>
          </div>
          <div style={{ flex: 1, minHeight: 60, overflowY: 'auto' }}>
            {tree.nodes.length === 0 ? (
              <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="还没有节点" />
            ) : (
              tree.nodes.map((n, i) => (
                <div
                  key={`${n.node_key}-${i}`}
                  onClick={() => setSelected(i)}
                  style={{
                    display: 'flex',
                    alignItems: 'center',
                    gap: 4,
                    padding: '3px 6px',
                    borderRadius: 4,
                    cursor: 'pointer',
                    background: selected === i ? '#e6f4ff' : undefined,
                    color: selected === i ? '#1677ff' : undefined,
                  }}
                >
                  <span style={{ fontSize: 10, color: '#94a3b8', width: 16 }}>{n.node_seq}</span>
                  <span
                    style={{
                      flex: 1,
                      fontSize: 12,
                      overflow: 'hidden',
                      textOverflow: 'ellipsis',
                      whiteSpace: 'nowrap',
                    }}
                  >
                    {n.name || n.node_key}
                  </span>
                  {n.action_json.type === 'hangup' || n.action_json.type === 'transfer' ? (
                    <Tooltip title="终止节点">
                      <span style={{ color: '#ff4d4f' }}>●</span>
                    </Tooltip>
                  ) : null}
                  {n.b_interrupt ? (
                    <Tooltip title="打断回流点">
                      <span style={{ color: '#fa8c16' }}>●</span>
                    </Tooltip>
                  ) : null}
                  {n.inherited ? (
                    <Tooltip title="继承自父模板（只读）">
                      <LinkOutlined style={{ fontSize: 11, color: '#faad14' }} />
                    </Tooltip>
                  ) : null}
                </div>
              ))
            )}
          </div>
          <div style={{ borderTop: '1px solid #f0f0f0', paddingTop: 8, marginTop: 8 }}>
            <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
              全局配置
            </Text>
            <div style={{ marginTop: 6 }}>
              <Field label="入口节点">
                <Select
                  size="small"
                  style={{ width: '100%' }}
                  allowClear
                  placeholder="（未设置）"
                  value={tree.template.entry_node || undefined}
                  onChange={(v?: string) => patchTemplate({ entry_node: v || '' })}
                  options={tree.nodes
                    .filter((n) => !n.inherited)
                    .map((n) => ({ value: n.node_key, label: n.node_key }))}
                />
              </Field>
              <Field label="全局不匹配节点">
                <Select
                  size="small"
                  style={{ width: '100%' }}
                  allowClear
                  placeholder="（未设置）"
                  value={tree.template.globals_json.mismatch || undefined}
                  onChange={(v?: string) =>
                    patchTemplate({ globals_json: { ...tree.template.globals_json, mismatch: v || '' } })
                  }
                  options={nodeOptions}
                />
              </Field>
              <Field label="全局静音节点">
                <Select
                  size="small"
                  style={{ width: '100%' }}
                  allowClear
                  placeholder="（未设置）"
                  value={tree.template.globals_json.silence || undefined}
                  onChange={(v?: string) =>
                    patchTemplate({ globals_json: { ...tree.template.globals_json, silence: v || '' } })
                  }
                  options={nodeOptions}
                />
              </Field>
              <Field label="全局公共节点">
                <Select
                  size="small"
                  style={{ width: '100%' }}
                  allowClear
                  placeholder="（未设置）"
                  value={tree.template.globals_json.public || undefined}
                  onChange={(v?: string) =>
                    patchTemplate({ globals_json: { ...tree.template.globals_json, public: v || '' } })
                  }
                  options={nodeOptions}
                />
              </Field>
              <div style={{ fontSize: 10, color: '#94a3b8' }}>
                不匹配：所有节点未命中且无 fallback 时进入；静音：barge-in 时播放；公共：任意节点可跳转
              </div>

              {/* 逻辑收敛（意图分类服务） */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 8, paddingTop: 8 }}>
                <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center' }}>
                  <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                    逻辑收敛
                  </Text>
                  <Switch
                    size="small"
                    checked={!!tree.template.globals_json.logic_converge_enabled}
                    onChange={(v) =>
                      patchTemplate({
                        globals_json: {
                          ...tree.template.globals_json,
                          logic_converge_enabled: v,
                          logic_converge_endpoint:
                            tree.template.globals_json.logic_converge_endpoint || 'http://127.0.0.1:18880/classify',
                        },
                      })
                    }
                  />
                </div>
                <Field label="服务地址">
                  <Input
                    size="small"
                    disabled={!tree.template.globals_json.logic_converge_enabled}
                    placeholder="http://127.0.0.1:18880/classify"
                    value={tree.template.globals_json.logic_converge_endpoint || ''}
                    onChange={(e) =>
                      patchTemplate({
                        globals_json: { ...tree.template.globals_json, logic_converge_endpoint: e.target.value },
                      })
                    }
                  />
                </Field>
                <Field label="超时(ms)">
                  <InputNumber
                    size="small"
                    style={{ width: '100%' }}
                    min={50}
                    max={5000}
                    disabled={!tree.template.globals_json.logic_converge_enabled}
                    placeholder="300"
                    value={tree.template.globals_json.logic_converge_timeout_ms}
                    onChange={(v) =>
                      patchTemplate({
                        globals_json: { ...tree.template.globals_json, logic_converge_timeout_ms: v ?? undefined },
                      })
                    }
                  />
                </Field>
                <div style={{ fontSize: 10, color: '#94a3b8' }}>
                  开启后，关键词都没命中时调用该服务做语义判定；服务返回 status=matched 且 confidence 达标才跳转，
                  超时或未命中则走「不匹配」兜底。请求体带当前节点子意图（id/label/priority）与 global_nodes。
                </div>
              </div>
            </div>
          </div>
        </Card>

        {/* 中：画布 */}
        <Card
          size="small"
          style={{ flex: 1, minWidth: 0, height: '100%', overflow: 'hidden' }}
          styles={{ body: { padding: 0, height: '100%', overflow: 'hidden' } }}
        >
          <div style={{ height: '100%', display: 'flex', flexDirection: 'column' }}>
            {/* 画布工具条：视图切换 / 缩放 / 自动排列 */}
            <div
              style={{
                display: 'flex',
                gap: 8,
                alignItems: 'center',
                padding: '4px 8px',
                borderBottom: '1px solid #f0f0f0',
                background: '#fff',
                flexWrap: 'wrap',
              }}
            >
              <Radio.Group size="small" value={viewMode} onChange={(e) => setViewMode(e.target.value)}>
                <Radio.Button value="canvas">画布</Radio.Button>
                <Radio.Button value="list">列表</Radio.Button>
              </Radio.Group>
              <span style={{ fontSize: 12, color: '#64748b' }}>缩放</span>
              <Slider
                min={0.3}
                max={1.6}
                step={0.1}
                value={zoom}
                onChange={(v: number) => setZoom(v)}
                style={{ width: 110 }}
              />
              <Button size="small" onClick={() => setZoom(1)}>
                100%
              </Button>
              <Button size="small" disabled={!tree.nodes.length} onClick={autoLayout}>
                自动排列
              </Button>
              <span style={{ fontSize: 11, color: '#94a3b8' }}>
                {tree.nodes.length} 节点
                {tree.nodes.length > 40 ? ' · 节点较多，建议用「列表」或缩放到 40% 以下' : ''}
              </span>
            </div>

            {viewMode === 'list' ? (
              <div style={{ flex: 1, minHeight: 0, overflow: 'auto', padding: 8 }}>
                <Table<FlowNode>
                  size="small"
                  rowKey="node_key"
                  dataSource={[...tree.nodes].sort((a, b) => a.node_seq - b.node_seq)}
                  pagination={{ pageSize: 50, showSizeChanger: false, showTotal: (t) => `共 ${t} 个节点` }}
                  onRow={(rec) => ({
                    onClick: () => setSelected(tree.nodes.findIndex((x) => x.node_key === rec.node_key)),
                    style: {
                      cursor: 'pointer',
                      background:
                        tree.nodes[selected]?.node_key === rec.node_key ? '#e6f4ff' : undefined,
                    },
                  })}
                  columns={[
                    { title: '序号', dataIndex: 'node_seq', width: 56 },
                    {
                      title: '节点',
                      width: 170,
                      render: (_: unknown, n: FlowNode) => (
                        <span>
                          <span style={{ fontFamily: 'ui-monospace, Consolas, monospace', fontSize: 11 }}>{n.node_key}</span>
                          <div style={{ fontSize: 12 }}>{n.name || '—'}</div>
                        </span>
                      ),
                    },
                    { title: '播放内容', render: (_: unknown, n: FlowNode) => nodePreview(n) },
                    { title: '关键词', width: 76, render: (_: unknown, n: FlowNode) => n.keys.length },
                    {
                      title: '动作 / 出边',
                      width: 190,
                      render: (_: unknown, n: FlowNode) => (
                        <Space size={2} wrap>
                          <Tag style={tagStyle}>{n.action_json.type || 'next'}</Tag>
                          {n.action_json.target ? <Tag style={tagStyle}>→ {n.action_json.target}</Tag> : null}
                          {n.fallback_json?.after ? <Tag color="orange" style={tagStyle}>不匹配→{n.fallback_json.after}</Tag> : null}
                          {n.fallback_json?.silence ? <Tag color="purple" style={tagStyle}>静音→{n.fallback_json.silence}</Tag> : null}
                        </Space>
                      ),
                    },
                  ]}
                />
              </div>
            ) : (
          <div
            ref={canvasRef}
            onMouseMove={onCanvasMouseMove}
            onMouseUp={() => {
              endDrag()
              if (linkFromRef.current) cancelLink()
            }}
            onMouseLeave={endDrag}
            style={{ flex: 1, minHeight: 0, width: '100%', overflow: 'auto' }}
          >
            <div style={{ position: 'relative', width: canvasW * zoom, height: canvasH * zoom }}>
            <div
              style={{
                position: 'absolute',
                left: 0,
                top: 0,
                width: canvasW,
                height: canvasH,
                transform: `scale(${zoom})`,
                transformOrigin: '0 0',
                backgroundImage: 'radial-gradient(#e2e8f0 1px, transparent 1px)',
                backgroundSize: '18px 18px',
              }}
            >
              <svg width={canvasW} height={canvasH} style={{ position: 'absolute', left: 0, top: 0, pointerEvents: 'none' }}>
                <defs>
                  <marker id="flow-arrow" markerWidth="8" markerHeight="8" refX="7" refY="3" orient="auto">
                    <path d="M0,0 L7,3 L0,6 Z" fill="#94a3b8" />
                  </marker>
                </defs>
                {links.map((l) => (
                  <g key={l.key}>
                    <path
                      d={l.d}
                      fill="none"
                      stroke={
                        l.kind === 'key'
                          ? '#94a3b8'
                          : l.kind === 'action'
                            ? '#1677ff'
                            : l.kind === 'fallback'
                              ? '#d46b08'
                              : '#722ed1'
                      }
                      strokeWidth={1.5}
                      strokeDasharray={l.kind === 'key' ? undefined : '5 4'}
                      markerEnd="url(#flow-arrow)"
                    />
                    {l.label ? (
                      <text x={l.mx} y={l.my} fontSize={10} fill="#64748b" textAnchor="middle">
                        {l.label}
                      </text>
                    ) : null}
                  </g>
                ))}
                {/* 拉线中的临时虚线 */}
                {linkFrom && linkPos
                  ? (() => {
                      const src = tree.nodes.find((x) => x.node_key === linkFrom)
                      if (!src) return null
                      const x1 = src.position_x + 95
                      const y1 = src.position_y + 70
                      const my = (y1 + linkPos.y) / 2
                      return (
                        <path
                          d={`M${x1},${y1} C${x1},${my} ${linkPos.x},${my} ${linkPos.x},${linkPos.y}`}
                          fill="none"
                          stroke="#1677ff"
                          strokeWidth={2}
                          strokeDasharray="6 4"
                        />
                      )
                    })()
                  : null}
              </svg>
              {/* 连线图例：节点之间靠「节点动作 / 关键词」建立关系，不是自由连线 */}
              <div
                style={{
                  position: 'absolute',
                  right: 12,
                  top: 8,
                  display: 'flex',
                  gap: 12,
                  fontSize: 11,
                  color: '#64748b',
                  background: 'rgba(255,255,255,0.9)',
                  padding: '3px 8px',
                  borderRadius: 4,
                  pointerEvents: 'none',
                }}
              >
                <span>
                  <span style={{ color: '#94a3b8' }}>——</span> 关键词跳转
                </span>
                <span>
                  <span style={{ color: '#1677ff' }}>----</span> 顺序 / 跳转动作
                </span>
                <span>
                  <span style={{ color: '#d46b08' }}>----</span> 不匹配
                </span>
                <span>
                  <span style={{ color: '#722ed1' }}>----</span> 静音
                </span>
              </div>
              {tree.nodes.length === 0 ? (
                <div style={{ position: 'absolute', left: 24, top: 24 }}>
                  <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="左侧点击「+ 节点」开始编排" />
                </div>
              ) : null}
              {treeLoading ? (
                <div style={{ position: 'absolute', right: 24, top: 24, display: 'flex', alignItems: 'center', gap: 8 }}>
                  <Spin size="small" />
                  <Text type="secondary" style={{ fontSize: 12 }}>
                    加载模板…
                  </Text>
                </div>
              ) : null}
              {tree.nodes.map((n, i) => (
                <Dropdown
                  key={`${n.node_key}-${i}`}
                  trigger={['contextMenu', 'hover']}
                  mouseEnterDelay={0.25}
                  menu={{ items: nodeMenuItems(n), onClick: ({ key }) => onNodeMenuClick(key, n) }}
                >
                  <Card
                    size="small"
                    onMouseDown={(e) => onCardMouseDown(e, i)}
                    onClick={() => setSelected(i)}
                    onMouseUp={(e) => {
                      if (linkFromRef.current) finishLink(e, n.node_key)
                    }}
                    style={{
                      position: 'absolute',
                      left: n.position_x,
                      top: n.position_y,
                      width: 190,
                      cursor: 'move',
                      userSelect: 'none',
                      opacity: n.inherited ? 0.65 : 1,
                      borderStyle: n.inherited ? 'dashed' : 'solid',
                      borderColor: selected === i ? '#1677ff' : undefined,
                      boxShadow: selected === i ? '0 0 0 2px rgba(22,119,255,.35)' : '0 1px 2px rgba(0,0,0,.06)',
                    }}
                    styles={{ body: { padding: 8 } }}
                  >
                  <div style={{ display: 'flex', alignItems: 'center', gap: 4 }}>
                    <span style={{ fontSize: 10, color: '#94a3b8' }}>{n.node_seq}</span>
                    <span
                      style={{
                        flex: 1,
                        fontSize: 12,
                        fontWeight: 500,
                        overflow: 'hidden',
                        textOverflow: 'ellipsis',
                        whiteSpace: 'nowrap',
                      }}
                    >
                      {n.name || n.node_key}
                    </span>
                    <Tag color={NODE_TYPE_COLOR[n.node_type] || 'blue'} style={tagStyle}>
                      {NODE_TYPE_LABEL[n.node_type] || 'TTS'}
                    </Tag>
                    {tree.template.entry_node === n.node_key ? (
                      <Tag color="green" style={tagStyle}>
                        入口
                      </Tag>
                    ) : null}
                  </div>
                  <div style={{ fontSize: 11, color: '#64748b', marginTop: 4, maxHeight: 28, overflow: 'hidden' }}>
                    {nodePreview(n)}
                  </div>
                  <div style={{ display: 'flex', flexWrap: 'wrap', gap: 2, marginTop: 4 }}>
                    {n.scene && n.scene !== 'unknown' ? (
                      <Tag color="purple" style={tagStyle}>
                        {SCENE_LABEL[n.scene] || n.scene}
                      </Tag>
                    ) : null}
                    {n.mode !== 'barge_in' ? (
                      <Tag style={tagStyle}>{MODE_LABEL[n.mode] || n.mode}</Tag>
                    ) : null}
                    {n.action_json.type && n.action_json.type !== 'next' ? (
                      <Tag color="red" style={tagStyle}>
                        {ACTION_LABEL[n.action_json.type] || n.action_json.type}
                      </Tag>
                    ) : null}
                    {n.fallback_json?.after ? (
                      <Tag color="orange" style={tagStyle}>
                        不匹配
                      </Tag>
                    ) : null}
                    {n.fallback_json?.silence ? (
                      <Tag color="purple" style={tagStyle}>
                        静音
                      </Tag>
                    ) : null}
                  </div>
                  {/* 连线手柄：拖到目标节点建立关系 */}
                  <div
                    title="拖到目标节点建立关系（跳转 / 静音 / 不匹配 / 关键词）"
                    onMouseDown={(e) => beginLink(e, n.node_key)}
                    onMouseUp={(e) => {
                      e.stopPropagation()
                      cancelLink()
                    }}
                    style={{
                      position: 'absolute',
                      right: -7,
                      bottom: -7,
                      width: 14,
                      height: 14,
                      borderRadius: '50%',
                      background: '#1677ff',
                      border: '2px solid #fff',
                      boxShadow: '0 1px 3px rgba(0,0,0,.25)',
                      cursor: 'crosshair',
                    }}
                  />
                  </Card>
                </Dropdown>
              ))}
            </div>
            </div>
          </div>
            )}
          </div>
        </Card>

        {/* 右：节点详情 */}
        <Card
          size="small"
          style={{ flex: '0 0 400px', width: 400, height: '100%', overflow: 'hidden' }}
          styles={{ body: { padding: 10, height: '100%', overflowY: 'auto' } }}
        >
          {!cur ? (
            <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="← 选择左侧节点进行编辑" />
          ) : (
            <>
              {cur.inherited ? (
                <Alert
                  type="warning"
                  showIcon
                  icon={<LinkOutlined />}
                  style={{ marginBottom: 8 }}
                  message="继承节点（只读）"
                  description="该节点继承自父模板，只读。如需定制，请在本模板新建同名节点覆盖父模板节点。"
                />
              ) : null}

              <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center', marginBottom: 4 }}>
                <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                  节点详情
                </Text>
                <Space size={0}>
                  <Button
                    size="small"
                    type="link"
                    icon={<CopyOutlined />}
                    disabled={ro}
                    onClick={() => copyNode(selected)}
                  >
                    复制节点
                  </Button>
                  <Button size="small" danger type="link" icon={<DeleteOutlined />} disabled={ro} onClick={() => delNode(selected)}>
                    删除节点
                  </Button>
                </Space>
              </div>
              <Field label="节点 ID（只读）">
                <Input
                  size="small"
                  value={cur.node_key}
                  readOnly
                  style={{ fontFamily: 'ui-monospace, Consolas, monospace', background: '#fafafa' }}
                />
              </Field>
              <Field label="节点名称">
                <Input size="small" value={cur.name} disabled={ro} onChange={(e) => patchNode({ name: e.target.value })} />
              </Field>
              <Field label="节点描述">
                <Input
                  size="small"
                  value={cur.description}
                  disabled={ro}
                  onChange={(e) => patchNode({ description: e.target.value })}
                />
              </Field>
              <Field label="节点序号（执行顺序参考）">
                <InputNumber
                  size="small"
                  style={{ width: '100%' }}
                  value={cur.node_seq}
                  disabled={ro}
                  onChange={(v) => patchNode({ node_seq: v ?? 0 })}
                />
              </Field>

              {/* 播放内容 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8 }}>
                <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center', marginBottom: 4 }}>
                  <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                    播放内容
                  </Text>
                  <Button type="link" size="small" icon={<PlusOutlined />} disabled={ro} onClick={addContent}>
                    添加段
                  </Button>
                </div>
                <Field label="节点类型">
                  <Select
                    size="small"
                    style={{ width: '100%' }}
                    value={cur.node_type}
                    disabled={ro}
                    onChange={(v: string) => patchNode({ node_type: v })}
                    options={NODE_TYPE_OPTIONS}
                  />
                </Field>
                {cur.contents.map((c, j) => (
                  <div
                    key={j}
                    style={{ border: '1px solid #f0f0f0', borderRadius: 6, padding: 8, marginBottom: 8, background: '#fafafa' }}
                  >
                    <div style={{ display: 'flex', alignItems: 'center', gap: 6, marginBottom: 4 }}>
                      <span style={{ fontSize: 10, color: '#94a3b8' }}>#{j + 1}</span>
                      <Select
                        size="small"
                        style={{ flex: 1 }}
                        value={c.ctype}
                        disabled={ro}
                        onChange={(v: FlowContent['ctype']) => patchContent(j, { ctype: v })}
                        options={CTYPE_OPTIONS}
                      />
                      <Button
                        size="small"
                        type="text"
                        danger
                        icon={<DeleteOutlined />}
                        disabled={ro}
                        onClick={() => delContent(j)}
                      />
                    </div>
                    {c.ctype === 'tts_text' ? (
                      <>
                        <Input.TextArea
                          rows={2}
                          value={c.text}
                          disabled={ro}
                          placeholder="TTS 放音文本，支持 {变量}"
                          style={{ fontSize: 12 }}
                          onChange={(e) => patchContent(j, { text: e.target.value })}
                        />
                        <div style={{ display: 'flex', alignItems: 'center', gap: 8, marginTop: 2 }}>
                          <span style={{ fontSize: 11, color: '#94a3b8' }}>语速</span>
                          <Slider
                            style={{ flex: 1, margin: '4px 0' }}
                            min={0.5}
                            max={2}
                            step={0.1}
                            value={c.speech_rate}
                            disabled={ro}
                            onChange={(v: number) => patchContent(j, { speech_rate: v })}
                          />
                          <span style={{ fontSize: 11, fontFamily: 'ui-monospace, Consolas, monospace', color: '#64748b' }}>
                            {c.speech_rate}
                          </span>
                        </div>
                      </>
                    ) : (
                      <>
                        <div style={{ display: 'flex', gap: 6 }}>
                          <Input
                            size="small"
                            value={c.audio_path}
                            disabled={ro}
                            placeholder="录音文件路径，如 /sounds/welcome.wav"
                            onChange={(e) => patchContent(j, { audio_path: e.target.value })}
                          />
                          <Upload
                            accept="audio/*"
                            showUploadList={false}
                            beforeUpload={(file) => {
                              void uploadAudio(file, j)
                              return false
                            }}
                          >
                            <Button size="small" icon={<CloudUploadOutlined />} disabled={ro}>
                              上传
                            </Button>
                          </Upload>
                        </div>
                        {c.audio_path ? (
                          <div style={{ display: 'flex', alignItems: 'center', gap: 6, marginTop: 4 }}>
                            <Tooltip title="试听录音">
                              <AudioOutlined style={{ color: '#1677ff' }} />
                            </Tooltip>
                            <audio
                              controls
                              preload="none"
                              src={audioSrc(c.audio_path)}
                              style={{ height: 28, flex: 1, maxWidth: '100%' }}
                            />
                          </div>
                        ) : null}
                      </>
                    )}
                  </div>
                ))}
                {cur.contents.length === 0 ? (
                  <Text type="secondary" style={{ fontSize: 12 }}>
                    无内容段（校验将失败）
                  </Text>
                ) : null}
              </div>

              {/* 场景与打断 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8 }}>
                <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                  场景与打断
                </Text>
                <div style={{ marginTop: 6 }}>
                  <Field label="场景意向">
                    <Select
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.scene}
                      disabled={ro}
                      onChange={(v: string) => patchNode({ scene: v })}
                      options={SCENE_OPTIONS}
                    />
                  </Field>
                  <Field label="打断模式">
                    <Select
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.mode}
                      disabled={ro}
                      onChange={(v: string) => patchNode({ mode: v })}
                      options={MODE_OPTIONS}
                    />
                  </Field>
                  <div style={{ marginBottom: 6 }}>
                    <Checkbox
                      checked={cur.b_interrupt}
                      disabled={ro}
                      onChange={(e) => patchNode({ b_interrupt: e.target.checked })}
                    >
                      <span style={{ fontSize: 12 }}>设为打断回流点</span>
                    </Checkbox>
                  </div>
                  <Field label="动态关键词调整">
                    <Input
                      size="small"
                      value={cur.adjust_keyword}
                      disabled={ro}
                      placeholder="同义词|别名（可空）"
                      onChange={(e) => patchNode({ adjust_keyword: e.target.value })}
                    />
                  </Field>
                </div>
              </div>

              {/* 时序参数 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8 }}>
                <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                  时序参数
                </Text>
                <div style={{ display: 'grid', gridTemplateColumns: '1fr 1fr', gap: 8, marginTop: 6 }}>
                  <Field label="最短说话(ms)">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.min_speak_ms}
                      disabled={ro}
                      onChange={(v) => patchNode({ min_speak_ms: v ?? 0 })}
                    />
                  </Field>
                  <Field label="最短静音(ms)">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.min_pause_ms}
                      disabled={ro}
                      onChange={(v) => patchNode({ min_pause_ms: v ?? 0 })}
                    />
                  </Field>
                  <Field label="等待超时(ms)">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.max_waiting_ms}
                      disabled={ro}
                      onChange={(v) => patchNode({ max_waiting_ms: v ?? 0 })}
                    />
                  </Field>
                  <Field label="最大录音(ms)">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.max_recording_ms}
                      disabled={ro}
                      onChange={(v) => patchNode({ max_recording_ms: v ?? 0 })}
                    />
                  </Field>
                  <Field label="重试次数">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.retry}
                      disabled={ro}
                      onChange={(v) => patchNode({ retry: v ?? 0 })}
                    />
                  </Field>
                  <Field label="音量增益">
                    <InputNumber
                      size="small"
                      step={0.1}
                      style={{ width: '100%' }}
                      value={cur.gain}
                      disabled={ro}
                      onChange={(v) => patchNode({ gain: v ?? 1 })}
                    />
                  </Field>
                </div>
              </div>

              {/* 关键词路由 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8 }}>
                <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center', marginBottom: 4 }}>
                  <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                    关键词路由（{cur.keys.length} 条）
                  </Text>
                  <Space size={0}>
                    <Button type="link" size="small" icon={<ImportOutlined />} disabled={ro} onClick={openBulk}>
                      批量配置
                    </Button>
                    <Button type="link" size="small" icon={<PlusOutlined />} disabled={ro} onClick={addKey}>
                      单条
                    </Button>
                  </Space>
                </div>
                {(kwExpanded ? cur.keys : cur.keys.slice(0, 20)).map((k, j) => (
                  <div key={j} style={{ border: '1px solid #f0f0f0', borderRadius: 6, padding: 8, marginBottom: 8 }}>
                    <div style={{ display: 'flex', gap: 6, marginBottom: 4 }}>
                      <Input
                        size="small"
                        value={k.match_re}
                        disabled={ro}
                        placeholder="正则，如 人工|客服"
                        onChange={(e) => patchKey(j, { match_re: e.target.value })}
                      />
                      <Button
                        size="small"
                        type="text"
                        danger
                        icon={<DeleteOutlined />}
                        disabled={ro}
                        onClick={() => delKey(j)}
                      />
                    </div>
                    <div style={{ display: 'flex', alignItems: 'center', gap: 6 }}>
                      <span style={{ fontSize: 11, color: '#94a3b8' }}>→</span>
                      <Select
                        size="small"
                        style={{ flex: 1 }}
                        value={k.goto_key || undefined}
                        disabled={ro}
                        placeholder="选择目标节点"
                        onChange={(v: string) => patchKey(j, { goto_key: v })}
                        options={nodeOptions}
                      />
                      <span style={{ fontSize: 11, color: '#94a3b8' }}>w</span>
                      <InputNumber
                        size="small"
                        style={{ width: 64 }}
                        value={k.weight}
                        disabled={ro}
                        onChange={(v) => patchKey(j, { weight: v ?? 0 })}
                      />
                    </div>
                  </div>
                ))}
                {cur.keys.length > 20 ? (
                  <div style={{ textAlign: 'center', marginBottom: 8 }}>
                    <Button size="small" type="link" onClick={() => setKwExpanded((v) => !v)}>
                      {kwExpanded ? '收起（只显示前 20 条）' : `还有 ${cur.keys.length - 20} 条，展开全部（可能卡顿）`}
                    </Button>
                  </div>
                ) : null}
                {cur.keys.length === 0 ? (
                  <Text type="secondary" style={{ fontSize: 12 }}>
                    无关键词（该节点只能顺序流转）。关键词多时用「批量配置」粘贴或导入 txt。
                  </Text>
                ) : null}
              </div>

              {/* 节点动作 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8 }}>
                <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                  节点动作
                </Text>
                <div style={{ marginTop: 6 }}>
                  <Field label="动作类型">
                    <Select
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.action_json.type || 'next'}
                      disabled={ro}
                      onChange={(v: string) => patchAction({ type: v })}
                      options={ACTION_OPTIONS}
                    />
                  </Field>
                  {cur.action_json.type === 'goto' ? (
                    <Field label="目标节点">
                      <Select
                        size="small"
                        style={{ width: '100%' }}
                        value={cur.action_json.target || undefined}
                        disabled={ro}
                        placeholder="选择目标节点"
                        onChange={(v: string) => patchAction({ target: v })}
                        options={tree.nodes.map((n) => ({ value: n.node_key, label: n.node_key }))}
                      />
                    </Field>
                  ) : null}
                  {cur.action_json.type === 'transfer' || cur.action_json.type === 'seat_group' ? (
                    <Field label="转接分机 / 座席组">
                      <Input
                        size="small"
                        value={cur.action_json.dest || ''}
                        disabled={ro}
                        placeholder="如 1001"
                        onChange={(e) => patchAction({ dest: e.target.value })}
                      />
                    </Field>
                  ) : null}
                  {cur.action_json.type === 'api_call' ? (
                    <>
                      <Field label="请求地址">
                        <Input
                          size="small"
                          value={cur.action_json.url || ''}
                          disabled={ro}
                          placeholder="https://..."
                          onChange={(e) => patchAction({ url: e.target.value })}
                        />
                      </Field>
                      <Field label="请求方法">
                        <Select
                          size="small"
                          style={{ width: '100%' }}
                          value={cur.action_json.method || 'GET'}
                          disabled={ro}
                          onChange={(v: string) => patchAction({ method: v })}
                          options={[
                            { value: 'GET', label: 'GET' },
                            { value: 'POST', label: 'POST' },
                          ]}
                        />
                      </Field>
                    </>
                  ) : null}
                </div>
              </div>

              {/* 不匹配 / 静音 兜底 */}
              <div style={{ borderTop: '1px solid #f0f0f0', marginTop: 4, paddingTop: 8, paddingBottom: 12 }}>
                <Text type="secondary" style={{ fontSize: 12, fontWeight: 600 }}>
                  不匹配 / 静音 跳转
                </Text>
                <div style={{ display: 'grid', gridTemplateColumns: '1fr 1fr', gap: 8, marginTop: 6 }}>
                  <Field label="重复次数">
                    <InputNumber
                      size="small"
                      style={{ width: '100%' }}
                      value={cur.fallback_json.repeat_max}
                      disabled={ro}
                      onChange={(v) => patchFallback({ repeat_max: v ?? 0 })}
                    />
                  </Field>
                  <Field label="不匹配跳转">
                    <Select
                      size="small"
                      style={{ width: '100%' }}
                      allowClear
                      placeholder="（无）"
                      value={cur.fallback_json.after || undefined}
                      disabled={ro}
                      onChange={(v?: string) => patchFallback({ after: v || '' })}
                      options={tree.nodes.filter((n) => n.node_key !== cur.node_key).map((n) => ({ value: n.node_key, label: `${n.node_key} · ${n.name || ''}` }))}
                    />
                  </Field>
                  <Field label="静音跳转">
                    <Select
                      size="small"
                      style={{ width: '100%' }}
                      allowClear
                      placeholder="（用模板全局静音节点）"
                      value={cur.fallback_json.silence || undefined}
                      disabled={ro}
                      onChange={(v?: string) => patchFallback({ silence: v || '' })}
                      options={tree.nodes.filter((n) => n.node_key !== cur.node_key).map((n) => ({ value: n.node_key, label: `${n.node_key} · ${n.name || ''}` }))}
                    />
                  </Field>
                </div>
                <div style={{ fontSize: 10, color: '#94a3b8', marginTop: 4 }}>
                  不匹配：客户说的话匹配不到任何关键词时；静音：客户长时间不说话时。留空则用模板级全局节点。
                </div>
              </div>
            </>
          )}
        </Card>
      </div>

      {/* 关键词批量配置 */}
      <Modal
        open={kwOpen}
        title={`批量配置关键词${cur ? ` · ${cur.name || cur.node_key}` : ''}`}
        width={720}
        okText={`写入（${kwParsed.rows.length} 条）`}
        cancelText="取消"
        onOk={applyBulk}
        onCancel={() => setKwOpen(false)}
      >
        <div style={{ display: 'flex', gap: 12, marginBottom: 8, flexWrap: 'wrap', alignItems: 'center' }}>
          <span style={{ fontSize: 12, color: '#64748b' }}>默认目标节点</span>
          <Select
            size="small"
            style={{ width: 220 }}
            value={kwTarget || undefined}
            placeholder="选择目标节点"
            onChange={(v: string) => setKwTarget(v)}
            options={tree.nodes
              .filter((n) => n.node_key !== cur?.node_key)
              .map((n) => ({ value: n.node_key, label: `${n.node_key} · ${n.name || ''}` }))}
          />
          <Radio.Group size="small" value={kwMode} onChange={(e) => setKwMode(e.target.value)}>
            <Radio.Button value="append">追加</Radio.Button>
            <Radio.Button value="replace">替换全部</Radio.Button>
          </Radio.Group>
          <Checkbox checked={kwSplit} onChange={(e) => setKwSplit(e.target.checked)}>
            按逗号/分号/顿号/竖线再拆分
          </Checkbox>
          <label
            style={{
              fontSize: 12,
              color: '#1677ff',
              cursor: 'pointer',
              border: '1px solid #d6e4ff',
              borderRadius: 4,
              padding: '2px 8px',
            }}
          >
            导入 txt / csv
            <input type="file" accept=".txt,.csv" style={{ display: 'none' }} onChange={handleKwFile} />
          </label>
        </div>
        <textarea
          value={kwText}
          onChange={(e) => setKwText(e.target.value)}
          placeholder={`每行一个关键词，可粘贴几万条，例如：\n你好\n我是家长\n怎么收费\n人工客服 => node_1\n# 井号开头是注释`}
          spellCheck={false}
          style={{
            width: '100%',
            height: 260,
            fontSize: 12,
            fontFamily: 'ui-monospace, Menlo, Consolas, monospace',
            padding: 8,
            border: '1px solid #d9d9d9',
            borderRadius: 6,
            resize: 'vertical',
            outline: 'none',
          }}
        />
        <div style={{ marginTop: 8, fontSize: 12, color: '#64748b' }}>
          解析结果：<b>{kwParsed.rows.length}</b> 条有效
          {kwParsed.dup ? `，去重 ${kwParsed.dup} 条` : ''}
          {kwParsed.invalid ? `，${kwParsed.invalid} 条缺少目标节点被跳过` : ''}
          {kwParsed.rows.length ? `　示例：${kwParsed.rows.slice(0, 5).map((r) => r.re).join('、')}` : ''}
        </div>
        <div style={{ marginTop: 4, fontSize: 11, color: '#94a3b8' }}>
          保存后画布每个目标节点只画一条线并标注「匹配 N 条」，不会因关键词多而卡顿。关键词存于该节点的 keys（JSONB）。
        </div>
      </Modal>

      {/* 拉线落点：选择关系类型 */}
      <Modal
        open={!!linkPick}
        title={linkPick ? `建立关系：${linkPick.from} → ${linkPick.to}` : '建立关系'}
        okText="确认"
        cancelText="取消"
        width={420}
        onOk={applyLink}
        onCancel={() => {
          setLinkPick(null)
          setLinkKeyRe('')
        }}
      >
        <div style={{ fontSize: 12, color: '#64748b', marginBottom: 8 }}>
          选择这条线代表的含义：目标节点将成为该节点的「下一级」或兜底去向。
        </div>
        <Radio.Group value={linkType} onChange={(e) => setLinkType(e.target.value)}>
          <Space direction="vertical" size={6}>
            <Radio value="goto">跳转动作（goto，无条件去这个节点）</Radio>
            <Radio value="fallback">不匹配去向（客户说的话匹配不上时）</Radio>
            <Radio value="silence">静音去向（客户长时间不说话时）</Radio>
            <Radio value="key">关键词跳转（客户说到指定内容时）</Radio>
          </Space>
        </Radio.Group>
        {linkType === 'key' ? (
          <div style={{ marginTop: 10 }}>
            <div style={{ fontSize: 12, color: '#64748b', marginBottom: 4 }}>匹配词 / 正则</div>
            <Input
              placeholder="例如：再见|拜拜|不需要"
              value={linkKeyRe}
              onChange={(e) => setLinkKeyRe(e.target.value)}
            />
          </div>
        ) : null}
      </Modal>

      {/* 对话模拟器 */}
      <Drawer
        title={
          <Space size={8}>
            <span>对话模拟器</span>
            {simNodeKey ? (
              <Text type="secondary" style={{ fontSize: 12 }}>
                当前节点 {simNodeKey}
              </Text>
            ) : null}
          </Space>
        }
        open={simOpen}
        onClose={() => setSimOpen(false)}
        width={420}
        extra={
          <Button size="small" onClick={() => void resetSim()}>
            重置
          </Button>
        }
        styles={{ body: { padding: 12, background: '#f7f8fa' }, footer: { padding: 8 } }}
        footer={
          <Space.Compact style={{ width: '100%' }}>
            <Input
              value={simInput}
              disabled={simBusy}
              placeholder="输入用户发言，回车发送"
              onChange={(e) => setSimInput(e.target.value)}
              onPressEnter={() => void simSend()}
            />
            <Button type="primary" loading={simBusy} onClick={() => void simSend()}>
              发送
            </Button>
          </Space.Compact>
        }
      >
        {simMsgs.length === 0 ? (
          <Empty image={Empty.PRESENTED_IMAGE_SIMPLE} description="输入模拟用户发言，观察话术路由与回复" />
        ) : (
          simMsgs.map((m, i) => (
            <div key={`${m.role}-${i}`} style={{ marginBottom: 8 }}>
              <div style={{ display: 'flex', justifyContent: m.role === 'ai' ? 'flex-start' : 'flex-end' }}>
                <div
                  style={{
                    maxWidth: '85%',
                    padding: '6px 10px',
                    borderRadius: 8,
                    fontSize: 13,
                    whiteSpace: 'pre-wrap',
                    background: m.role === 'ai' ? '#fff' : '#1677ff',
                    color: m.role === 'ai' ? '#1f2937' : '#fff',
                    border: m.role === 'ai' ? '1px solid #f0f0f0' : 'none',
                  }}
                >
                  {m.text}
                </div>
              </div>
              {m.meta ? (
                <div
                  style={{
                    fontSize: 11,
                    color: '#94a3b8',
                    marginTop: 2,
                    textAlign: m.role === 'ai' ? 'left' : 'right',
                  }}
                >
                  {m.meta}
                </div>
              ) : null}
            </div>
          ))
        )}
      </Drawer>
    </div>
  )
}

