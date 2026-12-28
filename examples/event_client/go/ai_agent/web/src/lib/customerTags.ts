// 客户分类元数据：任务号码池与客户库共用一套标签/颜色，避免两处不一致。
export interface CustomerTagMeta {
  label: string
  color: string
}

/** customer_tag → 展示文案（与后端 FinishByCallID 的落库值一一对应） */
export const CUSTOMER_TAGS: Record<string, CustomerTagMeta> = {
  intent_high: { label: '高意向', color: 'green' },
  intent_mid: { label: '中意向', color: 'cyan' },
  follow_up: { label: '待跟进', color: 'blue' },
  intent_low: { label: '意向低', color: 'default' },
  refused: { label: '明确拒绝', color: 'red' },
  no_answer: { label: '未接听', color: 'orange' },
}

/** 可筛选的分类（客户库标签页 / 号码池下拉） */
export const CUSTOMER_TAG_OPTIONS = [
  { value: 'intent_high', label: '高意向' },
  { value: 'intent_mid', label: '中意向' },
  { value: 'follow_up', label: '待跟进' },
  { value: 'intent_low', label: '意向低' },
  { value: 'refused', label: '明确拒绝' },
]

/** 取分类展示元数据（未知/空返回 undefined，由调用方决定占位符） */
export function customerTagMeta(tag?: string | null): CustomerTagMeta | undefined {
  if (!tag) return undefined
  return CUSTOMER_TAGS[tag]
}
