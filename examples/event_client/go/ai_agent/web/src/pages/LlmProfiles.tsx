import { useCallback, useEffect, useState } from 'react'
import {
  Alert,
  App,
  Button,
  Card,
  Form,
  Input,
  InputNumber,
  Modal,
  Select,
  Space,
  Switch,
  Table,
  Tag,
  Typography,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  ApiOutlined,
  DeleteOutlined,
  EditOutlined,
  PlusOutlined,
  ReloadOutlined,
  ThunderboltOutlined,
} from '@ant-design/icons'
import { api, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

/**
 * AI 模型配置（AI话术生成器设计.md §7.2 / §8.1）
 *
 * 话术生成器只认「OpenAI 兼容 chat completions」网关，
 * 所以 DeepSeek / 通义千问 / 本地 Ollama(v1) / one-api 都能用同一个配置页。
 * API Key 只在提交时上行一次，之后接口只回后 4 位（api_key_hint）。
 */
interface LlmProfile {
  profile_id: number
  name: string
  provider: string
  endpoint: string
  model: string
  has_api_key: boolean
  api_key_hint: string
  temperature: number
  max_tokens: number
  enabled: boolean
  created_at?: string
  updated_at?: string
}

interface ProfileForm {
  name: string
  provider: string
  endpoint: string
  model: string
  api_key?: string
  temperature: number
  max_tokens: number
  enabled: boolean
}

/** 常见网关预置：选中后自动填 endpoint / model，用户可改 */
const PROVIDER_PRESETS = [
  {
    value: 'deepseek',
    label: 'DeepSeek',
    endpoint: 'https://api.deepseek.com/v1/chat/completions',
    model: 'deepseek-chat',
  },
  {
    value: 'qwen',
    label: '通义千问（DashScope）',
    endpoint: 'https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions',
    model: 'qwen-plus',
  },
  {
    value: 'ollama',
    label: '本地 Ollama（/v1 兼容）',
    endpoint: 'http://127.0.0.1:11434/v1/chat/completions',
    model: 'qwen2.5:7b',
  },
  {
    value: 'openai_compat',
    label: '其他 OpenAI 兼容网关',
    endpoint: '',
    model: '',
  },
]

export default function LlmProfiles() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<ProfileForm>()
  const base = tenantId ? `${tenantBase(tenantId)}/llm` : ''

  const [rows, setRows] = useState<LlmProfile[]>([])
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [masterKeyReady, setMasterKeyReady] = useState(true)
  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<LlmProfile | null>(null)
  const [saving, setSaving] = useState(false)
  const [testingId, setTestingId] = useState(0)

  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<{ items: LlmProfile[]; master_key_ready?: boolean }>(`${base}/profiles`)
      setRows(res.items || [])
      setMasterKeyReady(res.master_key_ready !== false)
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载模型配置失败')
    } finally {
      setLoading(false)
    }
  }, [base])

  useEffect(() => {
    void load()
  }, [load])

  const openCreate = () => {
    setEditing(null)
    form.resetFields()
    form.setFieldsValue({
      name: '',
      provider: 'deepseek',
      endpoint: PROVIDER_PRESETS[0].endpoint,
      model: PROVIDER_PRESETS[0].model,
      temperature: 0.3,
      max_tokens: 4096,
      enabled: true,
    })
    setOpen(true)
  }

  const openEdit = (row: LlmProfile) => {
    setEditing(row)
    form.resetFields()
    form.setFieldsValue({
      name: row.name,
      provider: row.provider,
      endpoint: row.endpoint,
      model: row.model,
      api_key: '',
      temperature: row.temperature ?? 0.3,
      max_tokens: row.max_tokens ?? 4096,
      enabled: row.enabled !== false,
    })
    setOpen(true)
  }

  const submit = async () => {
    let values: ProfileForm
    try {
      values = await form.validateFields()
    } catch {
      return
    }
    const payload = {
      name: values.name?.trim(),
      provider: values.provider,
      endpoint: values.endpoint?.trim(),
      model: values.model?.trim(),
      api_key: values.api_key?.trim() || '',
      temperature: values.temperature,
      max_tokens: values.max_tokens,
      enabled: !!values.enabled,
    }
    setSaving(true)
    try {
      if (editing) {
        await api.patch(`${base}/profiles/${editing.profile_id}`, payload)
        message.success('模型配置已更新')
      } else {
        await api.post(`${base}/profiles`, payload)
        message.success('模型配置已创建')
      }
      setOpen(false)
      await load()
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setSaving(false)
    }
  }

  const remove = (row: LlmProfile) => {
    modal.confirm({
      title: `删除模型配置「${row.name}」？`,
      content: '删除后，已生成的话术不受影响；正在使用该模型的生成请求会失败。',
      okText: '删除',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: async () => {
        try {
          await api.del(`${base}/profiles/${row.profile_id}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const test = async (row: LlmProfile) => {
    setTestingId(row.profile_id)
    try {
      const res = await api.post<{ ok: boolean; cost_ms?: number; reply?: string; error?: string }>(
        `${base}/profiles/${row.profile_id}/test`,
      )
      if (res.ok) message.success(`连通正常（${res.cost_ms ?? 0}ms）：${res.reply || 'pong'}`)
      else message.error(`连通失败：${res.error || '未知错误'}`)
    } catch (e) {
      message.error((e as Error).message || '连通测试失败')
    } finally {
      setTestingId(0)
    }
  }

  const columns: ColumnsType<LlmProfile> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 160,
      render: (_: unknown, row) => (
        <Space direction="vertical" size={0}>
          <span style={{ fontWeight: 600 }}>{row.name}</span>
          <span className="muted">{row.provider}</span>
        </Space>
      ),
    },
    {
      title: '模型 / 地址',
      key: 'model',
      render: (_: unknown, row) => (
        <Space direction="vertical" size={0} style={{ maxWidth: 460 }}>
          <span className="mono">{row.model}</span>
          <Typography.Text type="secondary" style={{ fontSize: 12 }} ellipsis>
            {row.endpoint}
          </Typography.Text>
        </Space>
      ),
    },
    {
      title: 'API Key',
      key: 'key',
      width: 150,
      render: (_: unknown, row) =>
        row.has_api_key ? (
          <Tag color="green">sk-****{row.api_key_hint}</Tag>
        ) : (
          <Tag>未配置（内网模型可空）</Tag>
        ),
    },
    {
      title: '温度 / 上限',
      key: 'params',
      width: 130,
      render: (_: unknown, row) => (
        <span className="muted">
          T={row.temperature} · {row.max_tokens} tok
        </span>
      ),
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 90,
      render: (_: unknown, row) => (row.enabled === false ? <Tag>停用</Tag> : <Tag color="green">启用</Tag>),
    },
    {
      title: '操作',
      width: 240,
      render: (_: unknown, row) => (
        <Space size={0} wrap>
          <Button
            type="link"
            size="small"
            icon={<ThunderboltOutlined />}
            loading={testingId === row.profile_id}
            onClick={() => void test(row)}
          >
            测试
          </Button>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(row)}>
            编辑
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(row)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  const provider = Form.useWatch('provider', form)

  return (
    <Card size="small" bordered={false}>
      <Space wrap size={8} style={{ marginBottom: 12 }}>
        <Button icon={<ReloadOutlined />} loading={loading} onClick={() => void load()}>
          刷新
        </Button>
        <Button type="primary" icon={<PlusOutlined />} disabled={!base} onClick={openCreate}>
          新增模型
        </Button>
        <span className="muted">
          话术生成器只要求 OpenAI 兼容的 /chat/completions 接口；DeepSeek / 通义 / 本地 Ollama 均可。
        </span>
      </Space>

      {!base && <Alert type="warning" showIcon message="当前没有可用租户，请先在右上角选择租户" style={{ marginBottom: 12 }} />}
      {!masterKeyReady && (
        <Alert
          type="warning"
          showIcon
          style={{ marginBottom: 12 }}
          message="未配置加密主密钥"
          description="请设置环境变量 NSBC_LLM_MASTER_KEY 后重启服务，否则无法加密存储 API Key（生成功能将不可用）。"
        />
      )}
      {err && <Alert type="error" showIcon message={`加载失败：${err}`} style={{ marginBottom: 12 }} />}

      <Table<LlmProfile>
        size="small"
        rowKey="profile_id"
        loading={loading}
        columns={columns}
        dataSource={rows}
        pagination={false}
        locale={{ emptyText: '还没有模型配置，点击「新增模型」添加 DeepSeek / 通义 / 本地 Ollama' }}
      />

      <Modal
        open={open}
        title={editing ? `编辑模型 · ${editing.name}` : '新增模型'}
        okText="保存"
        cancelText="取消"
        confirmLoading={saving}
        onOk={() => void submit()}
        onCancel={() => setOpen(false)}
        destroyOnClose
      >
        <Form form={form} layout="vertical" size="small" style={{ marginTop: 8 }}>
          <Form.Item name="name" label="显示名" rules={[{ required: true, message: '请输入显示名' }]}>
            <Input maxLength={64} placeholder="DeepSeek 主力" />
          </Form.Item>
          <Form.Item name="provider" label="厂商" rules={[{ required: true, message: '请选择厂商' }]}>
            <Select
              options={PROVIDER_PRESETS.map((p) => ({ value: p.value, label: p.label }))}
              onChange={(v: string) => {
                const preset = PROVIDER_PRESETS.find((p) => p.value === v)
                if (preset) {
                  form.setFieldsValue({ endpoint: preset.endpoint, model: preset.model })
                }
              }}
            />
          </Form.Item>
          <Form.Item
            name="endpoint"
            label="接口地址"
            extra="完整 chat/completions 地址；也可只填 base（如 https://api.deepseek.com/v1），保存时自动补全"
            rules={[{ required: true, message: '请输入接口地址' }]}
          >
            <Input placeholder="https://api.deepseek.com/v1/chat/completions" />
          </Form.Item>
          <Form.Item name="model" label="模型名" rules={[{ required: true, message: '请输入模型名' }]}>
            <Input placeholder={provider === 'qwen' ? 'qwen-plus' : 'deepseek-chat'} />
          </Form.Item>
          <Form.Item
            name="api_key"
            label="API Key"
            extra={editing ? '留空表示不修改；只保存密文，接口不回显明文' : '内网 Ollama 可留空；云端模型必填'}
          >
            <Input.Password placeholder="sk-..." autoComplete="new-password" />
          </Form.Item>
          <Space size={16}>
            <Form.Item name="temperature" label="默认温度">
              <InputNumber min={0} max={2} step={0.1} style={{ width: 110 }} />
            </Form.Item>
            <Form.Item name="max_tokens" label="max tokens">
              <InputNumber min={256} max={32768} step={256} style={{ width: 130 }} />
            </Form.Item>
            <Form.Item name="enabled" label="启用" valuePropName="checked">
              <Switch checkedChildren="启用" unCheckedChildren="停用" />
            </Form.Item>
          </Space>
          <Alert
            type="info"
            showIcon
            icon={<ApiOutlined />}
            message="API Key 使用 AES-256-GCM 加密后入库；日志与接口都不返回明文。"
          />
        </Form>
      </Modal>
    </Card>
  )
}
