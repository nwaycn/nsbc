import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Checkbox,
  Col,
  Descriptions,
  Drawer,
  Empty,
  Form,
  Input,
  InputNumber,
  Modal,
  Row,
  Select,
  Space,
  Switch,
  Table,
  Tabs,
  Tag,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  ArrowLeftOutlined,
  DeleteOutlined,
  EditOutlined,
  FileSearchOutlined,
  ImportOutlined,
  PlusOutlined,
  ReloadOutlined,
  RobotOutlined,
  SaveOutlined,
  SearchOutlined,
  SyncOutlined,
  ThunderboltOutlined,
} from '@ant-design/icons'
import { Link, useSearchParams } from 'react-router-dom'
import { api, dbBase, qs } from '../lib/api'
import { aiGenApi, kbApi, samplesApi } from '../lib/aiAssets'
import type { GeneratedKbContent, KbDoc, KbQuestion } from '../lib/aiAssets'
import { useTenantId } from '../lib/auth'
import type { PageResult } from '../lib/types'

/** 知识库行（后端 knowledge_bases 表：主键 kb_id，归属到具体话术 scenario_id） */
interface KbRow {
  kb_id: string
  tenant_id?: string | null
  scenario_id?: string | null  // 知识库随话术
  name: string
  description?: string | null
  category?: string | null
  embedding_model?: string | null
  chunk_size?: number | null
  chunk_overlap?: number | null
  chunk_count?: number | null
  doc_count?: number | null
  index_status?: string | null
  last_indexed_at?: string | null
  enabled?: boolean | null
  created_at?: string | null
  updated_at?: string | null
}

/** 知识文档行：P0 走 /kb/:kb_id/docs 业务端点（含归属校验 + index_error） */
type DocRow = KbDoc

interface DocForm {
  title: string
  source_type: string
  content: string
}

interface FaqForm {
  question: string
  answer: string
  keywords?: string[]
}

interface KbForm {
  name: string
  description?: string
  category: string
  embedding_model?: string
  chunk_size: number
  chunk_overlap: number
  scenario_id?: string  // 归属话术
  enabled: boolean
}

interface Option {
  value: string
  label: string
}

interface ScenarioOption {
  scenario_id: string
  name?: string | null
  display_name?: string | null
}

const CATEGORY_OPTIONS: Option[] = [
  { value: 'product', label: '产品手册' },
  { value: 'faq', label: '常见问题' },
  { value: 'policy', label: '政策法规' },
  { value: 'knowledge', label: '通用知识' },
  { value: 'custom', label: '自定义' },
]

/** 索引状态：后端默认 ready，历史数据可能出现 pending / indexing / indexed / failed */
function indexStatusMeta(status?: string | null): { color: string; text: string } {
  switch (status) {
    case 'ready':
    case 'indexed':
      return { color: 'green', text: '已索引' }
    case 'indexing':
    case 'building':
    case 'chunking':
    case 'embedding':
      return { color: 'gold', text: '索引中' }
    case 'failed':
      return { color: 'red', text: '索引失败' }
    case 'pending':
      return { color: 'default', text: '待索引' }
    default:
      return { color: 'default', text: status || '未知' }
  }
}

function labelOf(options: Option[], value?: string | null): string {
  if (!value) return '—'
  return options.find((o) => o.value === value)?.label || value
}

function fmtTime(value?: string | null): string {
  if (!value) return '—'
  const d = new Date(value)
  return Number.isNaN(d.getTime()) ? String(value) : d.toLocaleString('zh-CN', { hour12: false })
}

export default function Knowledge() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<KbForm>()
  const [searchParams] = useSearchParams()

  const base = tenantId ? dbBase(tenantId) : ''
  /** 场景上下文：从「场景管理」行的「知识库」按钮进入时带 ?scenario=xxx */
  const scenarioParam = searchParams.get('scenario') || ''

  const [rows, setRows] = useState<KbRow[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize, setPageSize] = useState(20)
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [search, setSearch] = useState('')
  const [scenarioFilter, setScenarioFilter] = useState<string | undefined>(scenarioParam || undefined)
  const [statusFilter, setStatusFilter] = useState<'enabled' | 'disabled' | undefined>(undefined)
  const [scenarios, setScenarios] = useState<ScenarioOption[]>([])

  // URL 上的场景参数变化时同步筛选
  useEffect(() => {
    if (scenarioParam) setScenarioFilter(scenarioParam)
  }, [scenarioParam])

  // 拉话术列表（用于归属下拉 + 列表筛选）
  useEffect(() => {
    if (!base) return
    api
      .get<PageResult<ScenarioOption>>(`${base}/scenarios${qs({ page: 1, page_size: 200 })}`)
      .then((r) => setScenarios(r.items || []))
      .catch(() => setScenarios([]))
  }, [base])

  const scenarioLabel = useCallback(
    (sid?: string | null) => {
      if (!sid) return '—'
      const hit = scenarios.find((s) => s.scenario_id === sid)
      return hit?.display_name || hit?.name || sid
    },
    [scenarios],
  )

  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<KbRow | null>(null)
  const [saving, setSaving] = useState(false)

  const [docKb, setDocKb] = useState<KbRow | null>(null)
  const [docs, setDocs] = useState<DocRow[]>([])
  const [docsLoading, setDocsLoading] = useState(false)
  const [docsErr, setDocsErr] = useState('')
  const [docTab, setDocTab] = useState('docs')

  // 文档新建/编辑
  const [docForm] = Form.useForm<DocForm>()
  const [docOpen, setDocOpen] = useState(false)
  const [docEditing, setDocEditing] = useState<DocRow | null>(null)
  const [docSaving, setDocSaving] = useState(false)
  const [indexingId, setIndexingId] = useState(0)

  // FAQ 问答对
  const [faqForm] = Form.useForm<FaqForm>()
  const [questions, setQuestions] = useState<KbQuestion[]>([])
  const [questionsLoading, setQuestionsLoading] = useState(false)
  const [faqOpen, setFaqOpen] = useState(false)
  const [faqEditing, setFaqEditing] = useState<KbQuestion | null>(null)
  const [faqSaving, setFaqSaving] = useState(false)
  // 样例导入 + AI 生成 FAQ
  const [importingSample, setImportingSample] = useState(false)
  const [generatingFAQ, setGeneratingFAQ] = useState(0) // doc_id 正在生成
  // AI 生成知识库内容（文档 + FAQ 草稿）
  const [aiGenOpen, setAiGenOpen] = useState(false)
  const [aiTopic, setAiTopic] = useState('')
  const [aiGenerating, setAiGenerating] = useState(false)
  const [aiSaving, setAiSaving] = useState(false)
  const [aiResult, setAiResult] = useState<GeneratedKbContent | null>(null)
  const [aiCheckedDocs, setAiCheckedDocs] = useState<number[]>([])
  const [aiCheckedFaqs, setAiCheckedFaqs] = useState<number[]>([])
  // 一键 AI 补全（遍历文档抽 FAQ 并落库）
  const [aiFilling, setAiFilling] = useState(false)

  // ===== 知识库列表：服务端分页 =====
  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<PageResult<KbRow>>(
        `${base}/knowledge-bases${qs({
          page,
          page_size: pageSize,
          order_by: 'created_at DESC',
          // 场景上下文：服务端按归属过滤，total 与列表一致（否则会出现「共 N 个」却无行）
          ...(scenarioFilter ? { scenario_id: scenarioFilter } : {}),
        })}`,
      )
      setRows(res.items || [])
      setTotal(res.total || 0)
    } catch (e) {
      setRows([])
      setTotal(0)
      setErr((e as Error).message || '加载知识库失败')
    } finally {
      setLoading(false)
    }
  }, [base, page, pageSize, scenarioFilter])

  useEffect(() => {
    void load()
  }, [load])

  const filtered = useMemo(() => {
    let list = rows
    if (scenarioFilter) list = list.filter((r) => r.scenario_id === scenarioFilter)
    if (statusFilter === 'enabled') list = list.filter((r) => r.enabled !== false)
    if (statusFilter === 'disabled') list = list.filter((r) => r.enabled === false)
    const q = search.trim().toLowerCase()
    if (!q) return list
    return list.filter((r) => `${r.name || ''} ${r.description || ''} ${r.kb_id}`.toLowerCase().includes(q))
  }, [rows, search, scenarioFilter, statusFilter])

  // ===== 文档列表：走 /kb/:kb_id/docs（后端两跳归属校验，替代全局表） =====
  const loadDocs = useCallback(
    async (kb: KbRow) => {
      if (!tenantId) return
      setDocsLoading(true)
      setDocsErr('')
      try {
        const res = await kbApi.docs(tenantId, kb.kb_id)
        setDocs(res.items || [])
      } catch (e) {
        setDocs([])
        setDocsErr((e as Error).message || '加载文档失败')
      } finally {
        setDocsLoading(false)
      }
    },
    [tenantId],
  )

  const loadQuestions = useCallback(
    async (kb: KbRow) => {
      if (!tenantId) return
      setQuestionsLoading(true)
      try {
        const res = await kbApi.questions(tenantId, kb.kb_id)
        setQuestions(res.items || [])
      } catch (e) {
        setQuestions([])
        message.error((e as Error).message || '加载问答对失败')
      } finally {
        setQuestionsLoading(false)
      }
    },
    [tenantId, message],
  )

  /** 拉索引状态回写到 docKb（库级统计以服务端为准） */
  const refreshKbStatus = useCallback(
    async (kb: KbRow) => {
      if (!tenantId) return
      try {
        const st = await kbApi.indexStatus(tenantId, kb.kb_id)
        const patch = {
          index_status: st.index_status,
          doc_count: st.doc_count,
          chunk_count: st.chunk_count,
          last_indexed_at: st.last_indexed_at ?? null,
        }
        setDocKb((prev) => (prev && prev.kb_id === kb.kb_id ? { ...prev, ...patch } : prev))
        setRows((prev) => prev.map((r) => (r.kb_id === kb.kb_id ? { ...r, ...patch } : r)))
      } catch {
        /* 状态刷新失败不打扰用户 */
      }
    },
    [tenantId],
  )

  const openDocs = (kb: KbRow) => {
    setDocKb(kb)
    setDocTab('docs')
    setDocs([])
    setQuestions([])
    void loadDocs(kb)
  }

  // ===== 文档新建 / 编辑 =====
  const openDocCreate = () => {
    setDocEditing(null)
    docForm.resetFields()
    docForm.setFieldsValue({ title: '', source_type: 'manual', content: '' })
    setDocOpen(true)
  }

  const openDocEdit = (row: DocRow) => {
    setDocEditing(row)
    docForm.resetFields()
    docForm.setFieldsValue({
      title: row.title || '',
      source_type: row.source_type || 'manual',
      content: row.content || '',
    })
    setDocOpen(true)
  }

  const submitDoc = async () => {
    if (!tenantId || !docKb) return
    let values: DocForm
    try {
      values = await docForm.validateFields()
    } catch {
      return
    }
    setDocSaving(true)
    try {
      if (docEditing) {
        await kbApi.updateDoc(tenantId, docKb.kb_id, docEditing.doc_id, values)
        message.success('文档已保存，旧切片已清空，请重新索引')
      } else {
        await kbApi.createDoc(tenantId, docKb.kb_id, values)
        message.success('文档已创建（待索引）')
      }
      setDocOpen(false)
      setDocEditing(null)
      await Promise.all([loadDocs(docKb), refreshKbStatus(docKb)])
      await load()
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setDocSaving(false)
    }
  }

  /** 单篇索引：≤200KB 同步；>200KB 返回 202 转异步（前端提示后轮询） */
  const indexDoc = async (row: DocRow) => {
    if (!tenantId || !docKb) return
    setIndexingId(row.doc_id)
    try {
      const res = await kbApi.indexDoc(tenantId, docKb.kb_id, row.doc_id)
      if (res && (res as { async?: boolean }).async) {
        message.info('文档超过 200KB，已转异步索引，稍后刷新查看状态')
      } else {
        message.success(`索引完成，切片 ${res?.chunk_count ?? 0} 条`)
      }
      await Promise.all([loadDocs(docKb), refreshKbStatus(docKb)])
      await load()
    } catch (e) {
      message.error((e as Error).message || '索引失败')
    } finally {
      setIndexingId(0)
    }
  }

  const removeDoc = (row: DocRow) => {
    if (!tenantId || !docKb) return
    modal.confirm({
      title: `删除文档「${row.title}」？`,
      content: '会同时删除该文档的全部切片，不可恢复。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await kbApi.removeDoc(tenantId, docKb.kb_id, row.doc_id)
          message.success('已删除')
          await Promise.all([loadDocs(docKb), refreshKbStatus(docKb)])
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  // ===== FAQ 问答对 =====
  const openFaqCreate = () => {
    setFaqEditing(null)
    faqForm.resetFields()
    faqForm.setFieldsValue({ question: '', answer: '', keywords: [] })
    setFaqOpen(true)
  }

  const openFaqEdit = (row: KbQuestion) => {
    setFaqEditing(row)
    faqForm.resetFields()
    faqForm.setFieldsValue({
      question: row.question,
      answer: row.answer,
      keywords: row.keywords || [],
    })
    setFaqOpen(true)
  }

  const submitFaq = async () => {
    if (!tenantId || !docKb) return
    let values: FaqForm
    try {
      values = await faqForm.validateFields()
    } catch {
      return
    }
    setFaqSaving(true)
    try {
      if (faqEditing) {
        await kbApi.updateQuestion(tenantId, docKb.kb_id, faqEditing.kq_id, values)
        message.success('问答对已保存')
      } else {
        await kbApi.createQuestion(tenantId, docKb.kb_id, values)
        message.success('问答对已创建')
      }
      setFaqOpen(false)
      setFaqEditing(null)
      await loadQuestions(docKb)
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setFaqSaving(false)
    }
  }

  const removeFaq = (row: KbQuestion) => {
    if (!tenantId || !docKb) return
    modal.confirm({
      title: '删除该问答对？',
      content: row.question,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await kbApi.removeQuestion(tenantId, docKb.kb_id, row.kq_id)
          message.success('已删除')
          await loadQuestions(docKb)
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  // ===== 样例导入（P1 §H） =====
  const applySample = async () => {
    if (!tenantId) return
    setImportingSample(true)
    try {
      const res = await samplesApi.apply(tenantId, scenarioFilter || undefined)
      message.success(res.message || `导入完成：新建 ${res.created}，跳过 ${res.skipped}`)
      await load()
    } catch (e) {
      message.error((e as Error).message || '导入样例失败')
    } finally {
      setImportingSample(false)
    }
  }

  // ===== G2：从文档抽取 FAQ（只生成预览，确认后走原有新建 FAQ 落库） =====
  const generateFAQFromDoc = async (row: DocRow) => {
    if (!tenantId || !docKb) return
    try {
      // profile_id 缺省 → 后端走本机 ollama，无需模型配置
      setGeneratingFAQ(row.doc_id)
      const res = await aiGenApi.generateFAQ(tenantId, docKb.kb_id, row.doc_id)
      if (!res.items.length) {
        message.warning(res.note || '未抽取到问答对')
        return
      }
      // 批量落库：逐条走原有 createQuestion
      let ok = 0
      for (const it of res.items) {
        try {
          await kbApi.createQuestion(tenantId, docKb.kb_id, {
            question: it.question,
            answer: it.answer,
            keywords: it.keywords || [],
          })
          ok++
        } catch {
          /* 单条失败跳过 */
        }
      }
      message.success(`已生成并落库 ${ok}/${res.items.length} 条问答对`)
      await loadQuestions(docKb)
    } catch (e) {
      message.error((e as Error).message || '生成 FAQ 失败')
    } finally {
      setGeneratingFAQ(0)
    }
  }

  // ===== G3：按主题生成知识库内容（文档 + FAQ 草稿，人工勾选后落库） =====
  const generateKbDraft = async () => {
    if (!tenantId || !docKb || !aiTopic.trim()) return
    setAiGenerating(true)
    try {
      const res = await aiGenApi.generateKbContent(tenantId, docKb.kb_id, aiTopic.trim())
      if (!res.documents?.length && !res.faqs?.length) {
        message.warning(res.note || 'AI 未返回可解析内容，请换个主题描述重试')
        return
      }
      setAiResult(res)
      setAiCheckedDocs(res.documents.map((_, i) => i))
      setAiCheckedFaqs(res.faqs.map((_, i) => i))
    } catch (e) {
      message.error((e as Error).message || 'AI 生成失败')
    } finally {
      setAiGenerating(false)
    }
  }

  // ===== G4：一键 AI 补全（遍历已索引文档抽 FAQ 落库，完成后自动重建索引） =====
  const aiFill = async () => {
    if (!tenantId || !docKb) return
    setAiFilling(true)
    try {
      const res = await aiGenApi.fillKb(tenantId, docKb.kb_id, true, 5)
      message.success(
        `AI 补全完成：处理 ${res.docs_processed} 篇文档，新增 ${res.faqs_created} 条问答对` +
          (res.faqs_skipped ? `，跳过 ${res.faqs_skipped} 条重复` : '') +
          (res.auto_indexed ? '，已重建索引' : ''),
      )
      await Promise.all([loadDocs(docKb), loadQuestions(docKb), refreshKbStatus(docKb)])
    } catch (e) {
      message.error((e as Error).message || 'AI 补全失败')
    } finally {
      setAiFilling(false)
    }
  }

  const saveKbDraft = async () => {
    if (!tenantId || !docKb || !aiResult) return
    setAiSaving(true)
    try {
      let docs = 0
      for (const i of aiCheckedDocs) {
        const d = aiResult.documents[i]
        if (!d) continue
        await kbApi.createDoc(tenantId, docKb.kb_id, {
          title: d.title,
          content: d.content,
          source_type: 'ai_generated',
        })
        docs++
      }
      let faqs = 0
      for (const i of aiCheckedFaqs) {
        const q = aiResult.faqs[i]
        if (!q) continue
        await kbApi.createQuestion(tenantId, docKb.kb_id, {
          question: q.question,
          answer: q.answer,
          keywords: q.keywords || [],
        })
        faqs++
      }
      message.success(`已落库 ${docs} 篇文档、${faqs} 条问答对，请继续逐条审计后再索引`)
      setAiGenOpen(false)
      setAiResult(null)
      setAiTopic('')
      await Promise.all([loadDocs(docKb), loadQuestions(docKb), refreshKbStatus(docKb)])
    } catch (e) {
      message.error((e as Error).message || '落库失败')
    } finally {
      setAiSaving(false)
    }
  }

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: '新建知识库',
      description: '',
      category: 'faq',
      embedding_model: 'text-embedding-3-small',
      chunk_size: 512,
      chunk_overlap: 64,
      scenario_id: scenarioFilter || undefined,
      enabled: true,
    })
    setOpen(true)
  }

  const openEdit = (row: KbRow) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name || '',
      description: row.description || '',
      category: row.category || 'faq',
      embedding_model: row.embedding_model || '',
      chunk_size: row.chunk_size ?? 512,
      chunk_overlap: row.chunk_overlap ?? 64,
      scenario_id: row.scenario_id || undefined,
      enabled: row.enabled !== false,
    })
    setOpen(true)
  }

  // ===== 保存：新建走 POST /db/knowledge-bases，编辑走 PUT /db/knowledge-bases/{id} =====
  const submit = async () => {
    if (!base) return
    let values: KbForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }

    // 统计列与索引状态不由表单维护，编辑时必须原样回写，避免被覆盖为 0
    const payload = (id: string, prev: KbRow | null) => ({
      kb_id: id,
      name: (values.name || '').trim(),
      description: values.description || '',
      category: values.category,
      embedding_model: values.embedding_model || '',
      chunk_size: values.chunk_size ?? 512,
      chunk_overlap: values.chunk_overlap ?? 64,
      scenario_id: values.scenario_id || null,  // 归属话术（可空=平台公共库）
      chunk_count: prev?.chunk_count ?? 0,
      doc_count: prev?.doc_count ?? 0,
      index_status: prev?.index_status || 'pending',
      last_indexed_at: prev?.last_indexed_at || null,
      enabled: !!values.enabled,
    })

    setSaving(true)
    try {
      if (editing) {
        await api.put(`${base}/knowledge-bases/${encodeURIComponent(editing.kb_id)}`, payload(editing.kb_id, editing))
        message.success('知识库已保存')
      } else {
        const id = `kb-${Date.now().toString(36)}`
        await api.post(`${base}/knowledge-bases`, payload(id, null))
        message.success('知识库已创建')
      }
      setOpen(false)
      setEditing(null)
      await load()
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setSaving(false)
    }
  }

  /** 重新索引：走业务端点 POST /kb/:kb_id/reindex（异步 202，building 中重复提交 409） */
  const reindex = async (row: KbRow) => {
    if (!tenantId) return
    try {
      const res = await kbApi.reindex(tenantId, row.kb_id)
      message.success(`索引任务已提交（${res.total_docs} 篇文档，异步进行中）`)
      await load()
      if (docKb?.kb_id === row.kb_id) {
        await refreshKbStatus(row)
        // 索引是异步的，稍后再刷一次文档状态
        setTimeout(() => {
          void loadDocs(row)
          void refreshKbStatus(row)
        }, 2500)
      }
    } catch (e) {
      message.error((e as Error).message || '提交索引失败')
    }
  }

  const remove = (row: KbRow) => {
    if (!tenantId) return
    modal.confirm({
      title: `删除知识库「${row.name}」？`,
      content: `库内文档、切片与问答对会级联删除，且不可恢复（kb_id: ${row.kb_id}）。场景引用会被自动置空。`,
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          const res = await kbApi.removeKb(tenantId, row.kb_id)
          message.success(res.cleared_scenarios ? `已删除，清空 ${res.cleared_scenarios} 个场景引用` : '已删除')
          if (editing?.kb_id === row.kb_id) {
            setOpen(false)
            setEditing(null)
          }
          if (docKb?.kb_id === row.kb_id) setDocKb(null)
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const columns: ColumnsType<KbRow> = [
    {
      title: '知识库',
      dataIndex: 'name',
      render: (_: unknown, row) => (
        <div>
          <div style={{ fontWeight: 600 }}>{row.name}</div>
          <div className="muted">{row.description || '—'}</div>
        </div>
      ),
    },
    {
      title: '知识库 ID',
      dataIndex: 'kb_id',
      width: 160,
      render: (_: unknown, row) => <span className="mono">{row.kb_id}</span>,
    },
    {
      title: '归属话术',
      dataIndex: 'scenario_id',
      width: 160,
      render: (_: unknown, row) =>
        row.scenario_id ? <Tag color="purple">{scenarioLabel(row.scenario_id)}</Tag> : <Tag>公共库</Tag>,
    },
    {
      title: '分类',
      dataIndex: 'category',
      width: 110,
      render: (_: unknown, row) => <Tag color="blue">{labelOf(CATEGORY_OPTIONS, row.category)}</Tag>,
    },
    {
      title: '文档 / 切片',
      dataIndex: 'doc_count',
      width: 120,
      render: (_: unknown, row) => (
        <span>
          {row.doc_count ?? 0} / {row.chunk_count ?? 0}
        </span>
      ),
    },
    {
      title: '索引状态',
      dataIndex: 'index_status',
      width: 110,
      render: (_: unknown, row) => {
        const meta = indexStatusMeta(row.index_status)
        return <Tag color={meta.color}>{meta.text}</Tag>
      },
    },
    {
      title: '启用',
      dataIndex: 'enabled',
      width: 90,
      render: (_: unknown, row) =>
        row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>,
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.updated_at)}</span>,
    },
    {
      title: '操作',
      width: 260,
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button type="link" size="small" icon={<FileSearchOutlined />} onClick={() => openDocs(row)}>
            文档
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" icon={<SyncOutlined />} onClick={() => void reindex(row)}>
            重新索引
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const docColumns: ColumnsType<DocRow> = [
    {
      title: '文档标题',
      dataIndex: 'title',
      render: (_: unknown, row) => <span>{row.title || '—'}</span>,
    },
    {
      title: 'doc_id',
      dataIndex: 'doc_id',
      width: 90,
      render: (_: unknown, row) => <span className="mono">{row.doc_id}</span>,
    },
    {
      title: '来源',
      dataIndex: 'source_type',
      width: 100,
      render: (_: unknown, row) => <Tag>{row.source_type || 'manual'}</Tag>,
    },
    { title: '切片数', dataIndex: 'chunk_count', width: 90, render: (_: unknown, row) => row.chunk_count ?? 0 },
    {
      title: '状态',
      dataIndex: 'index_status',
      width: 120,
      render: (_: unknown, row) => {
        const meta = indexStatusMeta(row.index_status)
        return (
          <Space size={4}>
            <Tag color={meta.color}>{meta.text}</Tag>
            {row.index_error && (
              <Tag color="red" title={row.index_error}>
                失败原因
              </Tag>
            )}
          </Space>
        )
      },
    },
    {
      title: '更新时间',
      dataIndex: 'updated_at',
      width: 170,
      render: (_: unknown, row) => <span className="muted">{fmtTime(row.updated_at)}</span>,
    },
    {
      title: '操作',
      width: 290,
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button
            type="link"
            size="small"
            icon={<ThunderboltOutlined />}
            loading={indexingId === row.doc_id}
            onClick={() => void indexDoc(row)}
          >
            索引
          </Button>
          <Button
            type="link"
            size="small"
            loading={generatingFAQ === row.doc_id}
            onClick={() => void generateFAQFromDoc(row)}
          >
            生成FAQ
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openDocEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => removeDoc(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const faqColumns: ColumnsType<KbQuestion> = [
    {
      title: '问题',
      dataIndex: 'question',
      render: (_: unknown, row) => <span style={{ fontWeight: 600 }}>{row.question}</span>,
    },
    {
      title: '答案',
      dataIndex: 'answer',
      render: (_: unknown, row) => <span className="muted">{row.answer}</span>,
    },
    {
      title: '关键词',
      dataIndex: 'keywords',
      width: 180,
      render: (_: unknown, row) => (
        <Space size={4} wrap>
          {(row.keywords || []).map((k) => (
            <Tag key={k}>{k}</Tag>
          ))}
          {!(row.keywords || []).length && <span className="muted">—</span>}
        </Space>
      ),
    },
    {
      title: '命中',
      dataIndex: 'hits',
      width: 80,
      render: (_: unknown, row) => row.hits ?? 0,
    },
    {
      title: '操作',
      width: 130,
      render: (_: unknown, row) => (
        <Space size={0}>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openFaqEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => removeFaq(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  return (
    <Card size="small" bordered={false}>
      {scenarioParam && (
        <Alert
          type="info"
          showIcon
          style={{ marginBottom: 12 }}
          message={
            <span>
              当前场景：<b>{scenarioLabel(scenarioParam)}</b>
              <Link to="/scenes" style={{ marginLeft: 12 }}>
                <ArrowLeftOutlined /> 返回场景管理
              </Link>
            </span>
          }
          description="知识库随场景走：新建时会自动归属到该场景。一个场景只使用「关联知识库」里指定的那一个库，多库请在该场景编辑页切换。"
        />
      )}
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Input
          allowClear
          prefix={<SearchOutlined />}
          placeholder="搜索当前页（名称 / 描述 / ID）"
          style={{ width: 260 }}
          value={search}
          onChange={(e) => setSearch(e.target.value)}
        />
        <Select
          allowClear
          placeholder="按话术筛选"
          style={{ width: 200 }}
          value={scenarioFilter}
          onChange={(v) => setScenarioFilter(v || undefined)}
          options={scenarios.map((s) => ({
            value: s.scenario_id,
            label: s.display_name || s.name || s.scenario_id,
          }))}
        />
        <Select
          allowClear
          style={{ width: 110 }}
          placeholder="状态"
          value={statusFilter}
          onChange={(v: 'enabled' | 'disabled' | undefined) => setStatusFilter(v)}
          options={[
            { value: 'enabled', label: '启用' },
            { value: 'disabled', label: '停用' },
          ]}
        />
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={openCreate}>
          新建知识库
        </Button>
        <Button icon={<ImportOutlined />} disabled={!base} loading={importingSample} onClick={() => void applySample()}>
          导入样例
        </Button>
        <span className="muted">分页走服务端；搜索与筛选只过滤当前页。</span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<KbRow>
        size="small"
        rowKey="kb_id"
        loading={loading}
        columns={columns}
        dataSource={filtered}
        locale={{ emptyText: <Empty description={search ? '当前页没有匹配的知识库' : '暂无知识库，点击「新建知识库」创建'} /> }}
        pagination={{
          current: page,
          pageSize,
          total,
          showSizeChanger: true,
          pageSizeOptions: [10, 20, 50, 100],
          showTotal: (t) => `共 ${t} 个知识库`,
          onChange: (p, ps) => {
            setPage(ps === pageSize ? p : 1)
            setPageSize(ps)
          },
        }}
      />

      {/* 编辑 / 新建 */}
      <Drawer
        open={open}
        width={600}
        forceRender
        title={editing ? `编辑知识库 · ${editing.name}` : '新建知识库'}
        onClose={() => setOpen(false)}
        extra={
          <Space>
            <Button onClick={() => setOpen(false)}>取消</Button>
            <Button type="primary" icon={<SaveOutlined />} loading={saving} onClick={() => void submit()}>
              保存
            </Button>
          </Space>
        }
      >
        <Form form={form} layout="vertical" size="small">
          <Form.Item name="name" label="知识库名称" rules={[{ required: true, message: '请输入知识库名称' }]}>
            <Input maxLength={128} placeholder="例如：产品手册" />
          </Form.Item>

          <Form.Item name="description" label="描述">
            <Input.TextArea rows={2} maxLength={512} placeholder="这个知识库涵盖什么内容" />
          </Form.Item>

          <Form.Item
            name="scenario_id"
            label="归属话术"
            extra={
              scenarioFilter
                ? '知识库随当前场景，归属已锁定'
                : '知识库随话术走：删掉话术会级联清空此库。留空=平台公共库。'
            }
          >
            <Select
              allowClear
              disabled={!!scenarioFilter}
              placeholder="选择归属话术（可空=公共库）"
              options={scenarios.map((s) => ({
                value: s.scenario_id,
                label: s.display_name || s.name || s.scenario_id,
              }))}
            />
          </Form.Item>

          <Row gutter={12}>
            <Col span={12}>
              <Form.Item name="category" label="分类" rules={[{ required: true, message: '请选择分类' }]}>
                <Select options={CATEGORY_OPTIONS} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="embedding_model" label="Embedding 模型" extra="例如 text-embedding-3-small / bge-m3">
                <Input placeholder="text-embedding-3-small" />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="chunk_size" label="切片大小" extra="单个切片字符数">
                <InputNumber min={100} max={4000} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
            <Col span={12}>
              <Form.Item name="chunk_overlap" label="重叠字数" extra="相邻切片重叠字符数">
                <InputNumber min={0} max={1000} style={{ width: '100%' }} />
              </Form.Item>
            </Col>
          </Row>

          <Form.Item name="enabled" label="启用此知识库" valuePropName="checked">
            <Switch checkedChildren="启用" unCheckedChildren="停用" />
          </Form.Item>

          {editing && (
            <Alert
              type="info"
              showIcon
              message={`当前索引状态：${indexStatusMeta(editing.index_status).text}，最近索引：${fmtTime(editing.last_indexed_at)}`}
              description="文档数与切片数由后端统计，保存时原样保留；重新建立索引请使用列表里的「重新索引」。"
            />
          )}
        </Form>
      </Drawer>

      {/* 文档 / 问答对（同一个抽屉两个 Tab，入口仍在场景管理行内） */}
      <Drawer
        open={!!docKb}
        width={900}
        title={docKb ? `知识库内容 · ${docKb.name}` : '知识库内容'}
        onClose={() => setDocKb(null)}
        extra={
          <Space>
            <Button
              icon={<ReloadOutlined />}
              loading={docsLoading || questionsLoading}
              onClick={() => {
                if (!docKb) return
                void loadDocs(docKb)
                void loadQuestions(docKb)
                void refreshKbStatus(docKb)
              }}
            >
              刷新
            </Button>
            {docKb && (
              <Button icon={<SyncOutlined />} onClick={() => void reindex(docKb)}>
                整库索引
              </Button>
            )}
            {docKb && (
              <Button
                icon={<RobotOutlined />}
                loading={aiFilling}
                onClick={() => void aiFill()}
                title="遍历本库已索引文档，用模型自动抽取问答对并写入"
              >
                AI 自动补全
              </Button>
            )}
            {docKb && (
              <Button
                icon={<RobotOutlined />}
                onClick={() => {
                  setAiResult(null)
                  setAiGenOpen(true)
                }}
              >
                AI 生成内容
              </Button>
            )}
          </Space>
        }
      >
        {docKb && (
          <Descriptions size="small" column={3} bordered style={{ marginBottom: 12 }}>
            <Descriptions.Item label="知识库 ID">
              <span className="mono">{docKb.kb_id}</span>
            </Descriptions.Item>
            <Descriptions.Item label="索引状态">
              <Tag color={indexStatusMeta(docKb.index_status).color}>{indexStatusMeta(docKb.index_status).text}</Tag>
            </Descriptions.Item>
            <Descriptions.Item label="文档 / 切片">
              {docKb.doc_count ?? 0} / {docKb.chunk_count ?? 0}
            </Descriptions.Item>
            <Descriptions.Item label="最近索引">{fmtTime(docKb.last_indexed_at)}</Descriptions.Item>
            <Descriptions.Item label="切片参数">
              {docKb.chunk_size ?? 512} / {docKb.chunk_overlap ?? 64}
            </Descriptions.Item>
            <Descriptions.Item label="检索方式">
              pgvector 向量 + 关键词混合{docKb.embedding_model ? `（${docKb.embedding_model}）` : ''}
            </Descriptions.Item>
          </Descriptions>
        )}

        <Tabs
          activeKey={docTab}
          onChange={(k) => {
            setDocTab(k)
            // 切到 FAQ 时才拉问答对，省一次请求
            if (k === 'faq' && docKb && questions.length === 0) void loadQuestions(docKb)
          }}
          items={[
            {
              key: 'docs',
              label: `文档（${docs.length}）`,
              children: (
                <>
                  <Space style={{ marginBottom: 12 }}>
                    <Button type="primary" icon={<PlusOutlined />} onClick={openDocCreate}>
                      新建文档
                    </Button>
                    <span className="muted">单篇 ≤1MB；保存后需点「索引」才参与检索；修改正文会自动清空旧切片。</span>
                  </Space>
                  {docsErr && (
                    <Alert
                      type="error"
                      showIcon
                      style={{ marginBottom: 12 }}
                      message={`读取文档失败：${docsErr}`}
                    />
                  )}
                  <Table<DocRow>
                    size="small"
                    rowKey="doc_id"
                    loading={docsLoading}
                    columns={docColumns}
                    dataSource={docs}
                    locale={{ emptyText: <Empty description="该知识库暂无文档，点击「新建文档」录入" /> }}
                    pagination={{ pageSize: 10, showSizeChanger: false, showTotal: (t) => `共 ${t} 篇文档` }}
                  />
                </>
              ),
            },
            {
              key: 'faq',
              label: `问答对（${questions.length}）`,
              children: (
                <>
                  <Space style={{ marginBottom: 12 }}>
                    <Button type="primary" icon={<PlusOutlined />} onClick={openFaqCreate}>
                      新建问答对
                    </Button>
                    <span className="muted">问→答精确语料，命中率高于长文档切片；关键词留空不阻断，但会降低匹配率。</span>
                  </Space>
                  <Table<KbQuestion>
                    size="small"
                    rowKey="kq_id"
                    loading={questionsLoading}
                    columns={faqColumns}
                    dataSource={questions}
                    locale={{ emptyText: <Empty description="该知识库暂无问答对" /> }}
                    pagination={{ pageSize: 10, showSizeChanger: false, showTotal: (t) => `共 ${t} 条问答对` }}
                  />
                </>
              ),
            },
          ]}
        />
      </Drawer>

      {/* 文档新建 / 编辑 */}
      <Modal
        open={docOpen}
        width={760}
        title={docEditing ? `编辑文档 · ${docEditing.title}` : '新建文档'}
        onCancel={() => setDocOpen(false)}
        onOk={() => void submitDoc()}
        okText="保存"
        confirmLoading={docSaving}
        destroyOnClose
      >
        <Form form={docForm} layout="vertical" size="small">
          <Row gutter={12}>
            <Col span={16}>
              <Form.Item name="title" label="标题" rules={[{ required: true, message: '请输入标题' }]}>
                <Input maxLength={200} placeholder="例如：退费政策说明" />
              </Form.Item>
            </Col>
            <Col span={8}>
              <Form.Item name="source_type" label="来源">
                <Select
                  options={[
                    { value: 'manual', label: '人工录入' },
                    { value: 'paste', label: '粘贴文本' },
                  ]}
                />
              </Form.Item>
            </Col>
          </Row>
          <Form.Item
            name="content"
            label="正文（纯文本）"
            rules={[{ required: true, message: '请输入正文' }]}
            extra="按空行分段、按句末标点切片；保存后请点「索引」生成切片"
          >
            <Input.TextArea rows={14} maxLength={1024 * 1024} showCount />
          </Form.Item>
        </Form>
      </Modal>

      {/* AI 生成知识库内容（文档 + FAQ 草稿，人工勾选后落库） */}
      <Modal
        open={aiGenOpen}
        width={860}
        title="AI 生成知识库内容（草稿，需人工审计）"
        onCancel={() => setAiGenOpen(false)}
        footer={
          <Space>
            <Button onClick={() => setAiGenOpen(false)}>取消</Button>
            <Button type="primary" loading={aiSaving} disabled={!aiResult} onClick={() => void saveKbDraft()}>
              落库勾选内容
            </Button>
          </Space>
        }
        destroyOnClose
      >
        <Space direction="vertical" style={{ width: '100%' }} size={12}>
          <Input.TextArea
            rows={3}
            value={aiTopic}
            onChange={(e) => setAiTopic(e.target.value)}
            placeholder="例如：宁卫 NW 系列产品价格、库存与退换货政策；面向电话客服"
          />
          <Space>
            <Button
              icon={<RobotOutlined />}
              loading={aiGenerating}
              disabled={!aiTopic.trim()}
              onClick={() => void generateKbDraft()}
            >
              生成草稿
            </Button>
            <span className="muted">本机模型生成，约数十秒；结果默认全选，可取消不需要的条目</span>
          </Space>

          {aiResult && (
            <>
              <Card size="small" title={`文档（已选 ${aiCheckedDocs.length}/${aiResult.documents.length}）`}>
                <Checkbox.Group
                  style={{ width: '100%' }}
                  value={aiCheckedDocs}
                  onChange={(v) => setAiCheckedDocs(v as number[])}
                >
                  <Space direction="vertical" style={{ width: '100%' }}>
                    {aiResult.documents.map((d, i) => (
                      <Checkbox key={i} value={i} style={{ alignItems: 'flex-start' }}>
                        <b>{d.title}</b>
                        <div className="muted" style={{ whiteSpace: 'pre-wrap' }}>
                          {d.content.slice(0, 200)}
                          {d.content.length > 200 ? '…' : ''}
                        </div>
                      </Checkbox>
                    ))}
                  </Space>
                </Checkbox.Group>
              </Card>
              <Card size="small" title={`问答对（已选 ${aiCheckedFaqs.length}/${aiResult.faqs.length}）`}>
                <Checkbox.Group
                  style={{ width: '100%' }}
                  value={aiCheckedFaqs}
                  onChange={(v) => setAiCheckedFaqs(v as number[])}
                >
                  <Space direction="vertical" style={{ width: '100%' }}>
                    {aiResult.faqs.map((q, i) => (
                      <Checkbox key={i} value={i} style={{ alignItems: 'flex-start' }}>
                        <b>{q.question}</b>
                        <div className="muted">{q.answer}</div>
                      </Checkbox>
                    ))}
                  </Space>
                </Checkbox.Group>
              </Card>
              {aiResult.note && <Alert type="warning" showIcon message={aiResult.note} />}
            </>
          )}
        </Space>
      </Modal>

      {/* FAQ 新建 / 编辑 */}
      <Modal
        open={faqOpen}
        width={640}
        title={faqEditing ? '编辑问答对' : '新建问答对'}
        onCancel={() => setFaqOpen(false)}
        onOk={() => void submitFaq()}
        okText="保存"
        confirmLoading={faqSaving}
        destroyOnClose
      >
        <Form form={faqForm} layout="vertical" size="small">
          <Form.Item
            name="question"
            label="问题"
            rules={[{ required: true, message: '请输入问题' }, { max: 100, message: '最多 100 字' }]}
          >
            <Input placeholder="例如：课程怎么收费？" />
          </Form.Item>
          <Form.Item
            name="answer"
            label="答案"
            rules={[{ required: true, message: '请输入答案' }, { max: 500, message: '最多 500 字' }]}
          >
            <Input.TextArea rows={4} placeholder="例如：每学期三千八百元，含教材费。" />
          </Form.Item>
          <Form.Item name="keywords" label="关键词" extra="命中任一关键词加权；建议 2-5 个，留空不阻断">
            <Select mode="tags" tokenSeparators={[',', '，']} placeholder="价格 / 收费 / 学费" notFoundContent={null} />
          </Form.Item>
        </Form>
      </Modal>
    </Card>
  )
}
