/**
 * aiAssets.ts — 技能 / 知识库业务端点封装（P0）。
 *
 * 为什么单独一层：技能保存要写版本快照、绑定要走原子端点、文档/FAQ 要过归属校验，
 * 这些都不能用 /db/* 通用 CRUD（不 bump 配置版本、不触发热重载）。
 *
 * 路径约定（见 docs/AI智能技能与知识库管理.md §4.3 / §6.2 / §10）：
 *   /admin/v1/tenants/:tid/skills…
 *   /admin/v1/tenants/:tid/scenarios/:sid/skills/{bind|unbind|bind-role}
 *   /admin/v1/tenants/:tid/kb/:kb_id/{docs|questions|reindex|index-status|search}
 */
import { api, tenantBase } from './api'

export interface Skill {
  skill_id: string
  tenant_id?: string | null
  name: string
  display_name?: string | null
  version?: number | null
  description?: string | null
  category?: string | null
  system_prompt?: string | null
  trigger_words?: string[] | null
  trigger_pattern?: string | null
  overflow_check_llm?: boolean | null
  transfer_to?: string | null
  transfer_to_skill_id?: string | null
  confidence_threshold?: number | null
  priority?: number | null
  max_duration_sec?: number | null
  enabled?: boolean | null
  origin?: string | null
  created_by_user_id?: number | null
  created_at?: string | null
  updated_at?: string | null
}

/** 列表行：后端把技能平铺成 (scenario_id, bound_scenarios, skill) */
export interface SkillListRow {
  scenario_id: string
  bound_scenarios?: string[] | null
  skill: Skill
}

export interface SkillVersion {
  version_id: number
  skill_id: string
  version_no: number
  snapshot?: Record<string, unknown> | null
  change_log?: string | null
  change_type?: string | null
  created_by?: number | null
  created_at?: string | null
}

/** 技能可写字段（后端 SkillInput） */
export interface SkillInput {
  name: string
  display_name?: string | null
  description?: string | null
  category?: string | null
  system_prompt: string
  trigger_words?: string[]
  trigger_pattern?: string | null
  confidence_threshold?: number
  priority?: number
  transfer_to?: string | null
  transfer_to_skill_id?: string | null
  max_duration_sec?: number
  overflow_check_llm?: boolean
  enabled?: boolean
}

export interface KbDoc {
  doc_id: number
  kb_id: string
  title: string
  source_type?: string | null
  source_url?: string | null
  mime_type?: string | null
  file_size?: number | null
  content?: string | null
  chunk_count?: number | null
  index_status?: string | null
  index_error?: string | null
  indexed_at?: string | null
  updated_by?: number | null
  created_at?: string | null
  updated_at?: string | null
}

export interface KbQuestion {
  kq_id: number
  kb_id: string
  question: string
  answer: string
  keywords?: string[] | null
  hits: number
  good_answer: number
  bad_answer: number
  origin?: string | null
  created_at?: string | null
  updated_at?: string | null
}

export interface QuestionInput {
  question: string
  answer: string
  keywords?: string[]
}

export interface RagPreview {
  faq: Array<{ kq_id: number; question: string; answer: string; score: number }>
  chunks: Array<{ chunk_id: number; doc_id: number; content: string; score: number }>
  note?: string
}

// ===== 技能 =====
export const skillsApi = {
  list: (tid: string) => api.get<{ skills: SkillListRow[]; total: number }>(`${tenantBase(tid)}/skills`),
  create: (tid: string, body: SkillInput) => api.post<Skill>(`${tenantBase(tid)}/skills`, body),
  update: (tid: string, skillId: string, body: SkillInput) =>
    api.put<Skill>(`${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}`, body),
  remove: (tid: string, skillId: string) => api.del(`${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}`),
  versions: (tid: string, skillId: string) =>
    api.get<{ items: SkillVersion[]; total: number }>(
      `${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}/versions`,
    ),
  version: (tid: string, skillId: string, versionNo: number) =>
    api.get<SkillVersion>(`${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}/versions/${versionNo}`),
  rollback: (tid: string, skillId: string, versionNo: number) =>
    api.post<Skill>(`${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}/rollback`, { version_no: versionNo }),
  copy: (tid: string, skillId: string) =>
    api.post<Skill>(`${tenantBase(tid)}/skills/${encodeURIComponent(skillId)}/copy`),
}

// ===== 场景绑定（原子端点） =====
export const bindingApi = {
  bind: (tid: string, scenarioId: string, skillId: string) =>
    api.post<{ scenario_id: string; skills: string[] }>(
      `${tenantBase(tid)}/scenarios/${encodeURIComponent(scenarioId)}/skills/bind`,
      { skill_id: skillId },
    ),
  unbind: (tid: string, scenarioId: string, skillId: string) =>
    api.post<{ scenario_id: string; skills: string[] }>(
      `${tenantBase(tid)}/scenarios/${encodeURIComponent(scenarioId)}/skills/unbind`,
      { skill_id: skillId },
    ),
  bindRole: (tid: string, scenarioId: string, role: 'default' | 'fallback' | 'end', skillId: string) =>
    api.post(`${tenantBase(tid)}/scenarios/${encodeURIComponent(scenarioId)}/skills/bind-role`, {
      role,
      skill_id: skillId,
    }),
}

// ===== 知识库文档 / FAQ / 索引 =====
export const kbApi = {
  docs: (tid: string, kbId: string) =>
    api.get<{ items: KbDoc[]; total: number }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs`),
  createDoc: (tid: string, kbId: string, body: { title: string; source_type?: string; content: string }) =>
    api.post<KbDoc>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs`, body),
  updateDoc: (tid: string, kbId: string, docId: number, body: { title: string; source_type?: string; content: string }) =>
    api.put<KbDoc>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs/${docId}`, body),
  removeDoc: (tid: string, kbId: string, docId: number) =>
    api.del(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs/${docId}`),
  indexDoc: (tid: string, kbId: string, docId: number) =>
    api.post<{ doc_id: number; chunk_count: number; async?: boolean }>(
      `${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs/${docId}/index`,
    ),
  questions: (tid: string, kbId: string) =>
    api.get<{ items: KbQuestion[]; total: number }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/questions`),
  createQuestion: (tid: string, kbId: string, body: QuestionInput) =>
    api.post<KbQuestion>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/questions`, body),
  updateQuestion: (tid: string, kbId: string, kqId: number, body: QuestionInput) =>
    api.put<KbQuestion>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/questions/${kqId}`, body),
  removeQuestion: (tid: string, kbId: string, kqId: number) =>
    api.del(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/questions/${kqId}`),
  reindex: (tid: string, kbId: string) =>
    api.post<{ status: string; total_docs: number }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/reindex`),
  indexStatus: (tid: string, kbId: string) =>
    api.get<{
      kb_id: string
      index_status: string
      doc_count: number
      chunk_count: number
      index_error?: string | null
      last_indexed_at?: string | null
    }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/index-status`),
  removeKb: (tid: string, kbId: string) =>
    api.del<{ status: string; cleared_scenarios: number }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}`),
  search: (tid: string, kbId: string, query: string) =>
    api.post<RagPreview>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/search`, { query }),
}

// ===== 样例导入（P1 §H） =====
export const samplesApi = {
  /** 一键导入预置的上海宁卫客服样例（技能+知识库+文档+FAQ），幂等 */
  apply: (tid: string, scenarioId?: string) =>
    api.post<{ status: string; skipped: number; created: number; message: string }>(
      `${tenantBase(tid)}/samples/apply`,
      { scenario_id: scenarioId || '' },
    ),
}

// ===== AI 生成（G1 技能 / G2 FAQ / G3 知识库内容） =====
export type GeneratedSkillDraft = {
  display_name?: string
  description?: string
  category?: string
  system_prompt?: string
  trigger_words?: string[]
  priority?: number
  confidence_threshold?: number
}
export type GeneratedKbContent = {
  documents: Array<{ title: string; content: string }>
  faqs: Array<{ question: string; answer: string; keywords?: string[] }>
  raw?: string
  note?: string
}

export const aiGenApi = {
  /**
   * G1：生成完整技能草稿（名称/描述/分类/人设/触发词），前端回填表单供人工审计。
   * profile_id 可省略 —— 缺省时后端走本机 ollama，无需 API Key。
   */
  generateFullSkill: (tid: string, outline: string, skillName?: string, profileId?: number) =>
    api.post<{ skill: GeneratedSkillDraft | null; raw?: string; note?: string }>(
      `${tenantBase(tid)}/skills/generate-full`,
      { profile_id: profileId || 0, outline, skill_name: skillName || '' },
    ),
  /** G1 简化版：只生成 system_prompt */
  generateSkillPrompt: (tid: string, outline: string, skillName?: string) =>
    api.post<{ system_prompt: string }>(`${tenantBase(tid)}/skills/generate`, {
      profile_id: 0,
      outline,
      skill_name: skillName || '',
    }),
  /** G3：按主题生成知识库素材（文档 + FAQ 草稿），人工勾选后落库 */
  generateKbContent: (tid: string, kbId: string, topic: string, docCount = 2, faqCount = 6) =>
    api.post<GeneratedKbContent>(
      `${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/generate-content`,
      { profile_id: 0, topic, doc_count: docCount, faq_count: faqCount },
    ),
  /** G4：一键 AI 补全知识库（遍历已索引文档抽 FAQ 落库，可选自动重建索引） */
  fillKb: (tid: string, kbId: string, autoIndex = true, maxDocs = 5) =>
    api.post<{
      docs_processed: number
      faqs_created: number
      faqs_skipped: number
      auto_indexed: boolean
      message: string
    }>(`${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/ai-fill`, {
      profile_id: 0,
      auto_index: autoIndex,
      max_docs: maxDocs,
    }),
  /** G2：从文档抽取 FAQ 问答对（只生成不落库） */
  generateFAQ: (tid: string, kbId: string, docId: number, profileId?: number) =>
    api.post<{ items: Array<{ question: string; answer: string; keywords?: string[] }>; raw?: string; note?: string }>(
      `${tenantBase(tid)}/kb/${encodeURIComponent(kbId)}/docs/${docId}/generate-faq`,
      { profile_id: profileId || 0 },
    ),
}
