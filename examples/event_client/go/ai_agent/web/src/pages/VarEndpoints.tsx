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
  Tooltip,
  Typography,
} from 'antd'
import type { ColumnsType } from 'antd/es/table'
import {
  ApiOutlined,
  DeleteOutlined,
  EditOutlined,
  ExperimentOutlined,
  PlusOutlined,
  ReloadOutlined,
} from '@ant-design/icons'
import { api, tenantBase } from '../lib/api'
import { useTenantId } from '../lib/auth'

/**
 * 业务接口（AI话术变量改造.md §4 / §7.1）
 *
 * 节点级取数的外部接口注册表。取数一律同步返回：走到节点时带
 * call_id / 主叫 / 被叫 / 当前节点 / fetch_key 请求对端，由对端决定返回值。
 * 签名密钥只写不读，列表只显示 has_secret。
 */
interface VarEndpoint {
  endpoint_id: number
  name: string
  biz_line: string
  fetch_key: string
  method: string
  url: string
  headers_json: Record<string, unknown>
  envelope: boolean
  body_template: string
  sign_mode: string
  adapter: string
  timeout_ms: number
  retry: number
  on_fail: string
  var_map_json: Record<string, unknown>
  enabled: boolean
  has_secret: boolean
  created_at?: string
  updated_at?: string
}

interface EndpointForm {
  name: string
  biz_line: string
  fetch_key: string
  method: string
  url: string
  envelope: boolean
  body_template: string
  headers_text: string
  sign_mode: string
  sign_secret: string
  adapter: string
  timeout_ms: number
  retry: number
  on_fail: string
  var_map_text: string
  enabled: boolean
}

interface TestResult {
  ok: boolean
  failed: boolean
  elapsed_ms: number
  on_fail: string
  vars: Record<string, string>
  speak: string
  action_hint: string
  fallback_text: string
  request?: Record<string, string>
}

const ON_FAIL_OPTIONS = [
  { value: 'fallback_text', label: '念兜底句（fallback_text）' },
  { value: 'use_default', label: '用静态默认值（use_default）' },
  { value: 'transfer', label: '转人工（transfer）' },
  { value: 'hangup', label: '挂断（hangup）' },
]

const EMPTY_FORM: EndpointForm = {
  name: '',
  biz_line: '',
  fetch_key: '',
  method: 'POST',
  url: '',
  envelope: true,
  body_template: '',
  headers_text: '{}',
  sign_mode: 'hmac_sha256',
  sign_secret: '',
  adapter: 'direct',
  timeout_ms: 1200,
  retry: 0,
  on_fail: 'fallback_text',
  var_map_text: '{}',
  enabled: true,
}

/** JSON 文本 → 对象；空串当作 {} */
function parseJSON(text: string, field: string): Record<string, unknown> {
  const s = (text || '').trim()
  if (!s) return {}
  try {
    const v = JSON.parse(s)
    if (v && typeof v === 'object' && !Array.isArray(v)) return v as Record<string, unknown>
    throw new Error('必须是 JSON 对象')
  } catch (e) {
    throw new Error(`${field} 不是合法 JSON：${(e as Error).message}`)
  }
}

export default function VarEndpoints() {
  const tenantId = useTenantId()
  const { message, modal } = App.useApp()
  const [form] = Form.useForm<EndpointForm>()
  const base = tenantId ? `${tenantBase(tenantId)}/var` : ''

  const [rows, setRows] = useState<VarEndpoint[]>([])
  const [loading, setLoading] = useState(false)
  const [err, setErr] = useState('')
  const [masterKeyReady, setMasterKeyReady] = useState(true)
  const [open, setOpen] = useState(false)
  const [editing, setEditing] = useState<VarEndpoint | null>(null)
  const [saving, setSaving] = useState(false)
  const envelopeOn = Form.useWatch('envelope', form) !== false

  // 测试调用
  const [testTarget, setTestTarget] = useState<VarEndpoint | null>(null)
  const [testForm] = Form.useForm<{
    call_id: string
    caller: string
    callee: string
    node_key: string
  }>()
  const [testing, setTesting] = useState(false)
  const [testResult, setTestResult] = useState<TestResult | null>(null)

  const load = useCallback(async () => {
    if (!base) return
    setLoading(true)
    setErr('')
    try {
      const res = await api.get<{ items: VarEndpoint[]; master_key_ready?: boolean }>(`${base}/endpoints`)
      setRows(res.items || [])
      setMasterKeyReady(res.master_key_ready !== false)
    } catch (e) {
      setRows([])
      setErr((e as Error).message || '加载业务接口失败')
    } finally {
      setLoading(false)
    }
  }, [base])

  useEffect(() => {
    void load()
  }, [load])

  const openCreate = () => {
    setEditing(null)
    form.setFieldsValue(EMPTY_FORM)
    setOpen(true)
  }

  const openEdit = (row: VarEndpoint) => {
    setEditing(row)
    form.setFieldsValue({
      name: row.name,
      biz_line: row.biz_line || '',
      fetch_key: row.fetch_key,
      method: row.method || 'POST',
      url: row.url,
      envelope: row.envelope !== false,
      body_template: row.body_template || '',
      headers_text: JSON.stringify(row.headers_json || {}, null, 2),
      sign_mode: row.sign_mode || 'hmac_sha256',
      sign_secret: '',
      adapter: row.adapter || 'direct',
      timeout_ms: row.timeout_ms || 1200,
      retry: row.retry || 0,
      on_fail: row.on_fail || 'fallback_text',
      var_map_text: JSON.stringify(row.var_map_json || {}, null, 2),
      enabled: row.enabled !== false,
    })
    setOpen(true)
  }

  const submit = async () => {
    const v = await form.validateFields()
    let headers: Record<string, unknown>
    let varMap: Record<string, unknown>
    try {
      headers = parseJSON(v.headers_text, '请求头')
      varMap = parseJSON(v.var_map_text, '出参映射')
    } catch (e) {
      message.error((e as Error).message)
      return
    }
    const payload = {
      name: v.name.trim(),
      biz_line: v.biz_line?.trim() || '',
      fetch_key: v.fetch_key.trim(),
      method: v.method,
      url: v.url.trim(),
      envelope: v.envelope,
      body_template: v.body_template || '',
      headers_json: headers,
      sign_mode: v.sign_mode,
      adapter: v.adapter,
      timeout_ms: v.timeout_ms,
      retry: v.retry,
      on_fail: v.on_fail,
      var_map_json: varMap,
      enabled: v.enabled,
      // 留空 = 不修改（编辑时保留原密钥）
      ...(v.sign_secret ? { sign_secret: v.sign_secret } : {}),
    }
    setSaving(true)
    try {
      if (editing) {
        await api.patch(`${base}/endpoints/${editing.endpoint_id}`, payload)
        message.success('已保存')
      } else {
        await api.post(`${base}/endpoints`, payload)
        message.success('已新增')
      }
      setOpen(false)
      await load()
    } catch (e) {
      message.error((e as Error).message || '保存失败')
    } finally {
      setSaving(false)
    }
  }

  const remove = (row: VarEndpoint) => {
    modal.confirm({
      title: `删除业务接口「${row.name}」？`,
      content: '已配置该接口取数的节点会在下次通话走兜底话术。',
      okButtonProps: { danger: true },
      onOk: async () => {
        try {
          await api.del(`${base}/endpoints/${row.endpoint_id}`)
          message.success('已删除')
          await load()
        } catch (e) {
          message.error((e as Error).message || '删除失败')
        }
      },
    })
  }

  const openTest = (row: VarEndpoint) => {
    setTestTarget(row)
    setTestResult(null)
    const now = new Date()
    const pad = (n: number) => String(n).padStart(2, '0')
    testForm.setFieldsValue({
      call_id: `test-${now.getFullYear()}${pad(now.getMonth() + 1)}${pad(now.getDate())}${pad(now.getHours())}${pad(now.getMinutes())}${pad(now.getSeconds())}`,
      caller: '95566',
      callee: '13800138000',
      node_key: 'test_node',
    })
  }

  const runTest = async () => {
    if (!testTarget) return
    const v = await testForm.validateFields()
    setTesting(true)
    setTestResult(null)
    try {
      const res = await api.post<TestResult>(`${base}/endpoints/${testTarget.endpoint_id}/test`, v)
      setTestResult(res)
    } catch (e) {
      message.error((e as Error).message || '测试失败')
    } finally {
      setTesting(false)
    }
  }

  const columns: ColumnsType<VarEndpoint> = [
    {
      title: '名称',
      dataIndex: 'name',
      width: 200,
      render: (v: string, r) => (
        <Space direction="vertical" size={0}>
          <Text strong>{v}</Text>
          <Text type="secondary" style={{ fontSize: 11 }}>
            {r.biz_line || '未填业务线'}
          </Text>
        </Space>
      ),
    },
    {
      title: '查询标记',
      dataIndex: 'fetch_key',
      width: 160,
      render: (v: string) => <Tag color="blue">{v}</Tag>,
    },
    {
      title: 'URL',
      dataIndex: 'url',
      ellipsis: true,
      render: (v: string, r) => (
        <Space direction="vertical" size={0}>
          <Text style={{ fontSize: 12 }}>{v}</Text>
          <Text type="secondary" style={{ fontSize: 11 }}>
            {r.method} · {r.envelope ? '标准信封' : '自定义 Body'}
          </Text>
        </Space>
      ),
    },
    {
      title: '超时/重试',
      width: 110,
      render: (_, r) => (
        <Text style={{ fontSize: 12 }}>
          {r.timeout_ms}ms / {r.retry}次
        </Text>
      ),
    },
    {
      title: '失败处理',
      dataIndex: 'on_fail',
      width: 130,
      render: (v: string) => {
        const map: Record<string, { c: string; t: string }> = {
          fallback_text: { c: 'orange', t: '念兜底句' },
          use_default: { c: 'cyan', t: '用默认值' },
          transfer: { c: 'purple', t: '转人工' },
          hangup: { c: 'red', t: '挂断' },
        }
        const it = map[v] || { c: 'default', t: v }
        return <Tag color={it.c}>{it.t}</Tag>
      },
    },
    {
      title: '签名',
      width: 100,
      render: (_, r) =>
        r.sign_mode === 'none' ? (
          <Tag>不签名</Tag>
        ) : r.has_secret ? (
          <Tag color="green">已配置</Tag>
        ) : (
          <Tooltip title="sign_mode=hmac_sha256 但没有密钥，取数会失败">
            <Tag color="red">缺密钥</Tag>
          </Tooltip>
        ),
    },
    {
      title: '状态',
      dataIndex: 'enabled',
      width: 80,
      render: (v: boolean) => (v ? <Tag color="green">启用</Tag> : <Tag>停用</Tag>),
    },
    {
      title: '操作',
      width: 190,
      render: (_, r) => (
        <Space size={0}>
          <Button type="link" size="small" icon={<EditOutlined />} onClick={() => openEdit(r)}>
            编辑
          </Button>
          <Button type="link" size="small" icon={<ExperimentOutlined />} onClick={() => openTest(r)}>
            测试
          </Button>
          <Button type="link" size="small" danger icon={<DeleteOutlined />} onClick={() => remove(r)}>
            删除
          </Button>
        </Space>
      ),
    },
  ]

  return (
    <Card
      title={
        <Space>
          <ApiOutlined />
          业务接口
        </Space>
      }
      extra={
        <Space>
          <Button icon={<ReloadOutlined />} onClick={() => void load()} loading={loading}>
            刷新
          </Button>
          <Button type="primary" icon={<PlusOutlined />} onClick={openCreate}>
            新增接口
          </Button>
        </Space>
      }
    >
      <Alert
        type="info"
        showIcon
        style={{ marginBottom: 12 }}
        message="走到节点才查，由对端决定返回值"
        description={
          <span style={{ fontSize: 12 }}>
            节点播报前，系统带 <Text code>call_id</Text> / 主叫 / 被叫 / 当前节点 /{' '}
            <Text code>fetch_key</Text> 请求这里配置的接口，同步拿回变量并填充台词里的{' '}
            <Text code>{'{{变量}}'}</Text>。异步接口需另配中间件转同步。
          </span>
        }
      />
      {!masterKeyReady && (
        <Alert
          type="warning"
          showIcon
          style={{ marginBottom: 12 }}
          message="未配置主密钥（NSBC_LLM_MASTER_KEY），无法保存签名密钥"
          description="其余字段可正常保存；签名密钥请先配置主密钥后再填。"
        />
      )}
      {err && <Alert type="error" showIcon style={{ marginBottom: 12 }} message={err} />}
      <Table
        size="small"
        rowKey="endpoint_id"
        loading={loading}
        columns={columns}
        dataSource={rows}
        pagination={false}
        locale={{ emptyText: '还没有业务接口，点右上角「新增接口」' }}
      />

      <Modal
        open={open}
        title={editing ? `编辑业务接口 · ${editing.name}` : '新增业务接口'}
        onCancel={() => setOpen(false)}
        onOk={() => void submit()}
        confirmLoading={saving}
        width={720}
        okText="保存"
        destroyOnClose
      >
        <Form form={form} layout="vertical" initialValues={EMPTY_FORM}>
          <Space style={{ display: 'flex' }} align="start">
            <Form.Item name="name" label="名称" rules={[{ required: true, message: '填个便于识别的名字' }]} style={{ flex: 1 }}>
              <Input placeholder="中行信用卡账单查询" />
            </Form.Item>
            <Form.Item name="biz_line" label="业务线" style={{ flex: 1 }}>
              <Input placeholder="信用卡中心 / 个人贷款 / 理赔" />
            </Form.Item>
          </Space>
          <Space style={{ display: 'flex' }} align="start">
            <Form.Item
              name="fetch_key"
              label="查询标记 fetch_key"
              tooltip="原样带给对端，由它决定查什么；租户内唯一"
              rules={[{ required: true, message: '必填' }]}
              style={{ flex: 1 }}
            >
              <Input placeholder="bill_detail" />
            </Form.Item>
            <Form.Item name="method" label="方法" style={{ width: 110 }}>
              <Select options={[{ value: 'POST' }, { value: 'GET' }]} />
            </Form.Item>
            <Form.Item name="adapter" label="适配" style={{ width: 150 }} tooltip="异步对端选 middleware，走中间件转同步">
              <Select
                options={[
                  { value: 'direct', label: '直连对端' },
                  { value: 'middleware', label: '走中间件' },
                ]}
              />
            </Form.Item>
          </Space>
          <Form.Item name="url" label="URL" rules={[{ required: true, message: '必填' }]}>
            <Input placeholder="https://api.bank.com/v1/cc/bill" />
          </Form.Item>

          <Space style={{ display: 'flex' }} align="start">
            <Form.Item name="envelope" label="标准信封" valuePropName="checked" style={{ width: 130 }}>
              <Switch checkedChildren="开" unCheckedChildren="关" />
            </Form.Item>
            <Form.Item name="timeout_ms" label="超时(ms)" style={{ width: 130 }} tooltip="下限 200，上限 5000">
              <InputNumber min={200} max={5000} step={100} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item name="retry" label="重试次数" style={{ width: 110 }} tooltip="客户在等，建议 0">
              <InputNumber min={0} max={2} style={{ width: '100%' }} />
            </Form.Item>
            <Form.Item name="on_fail" label="失败处理" style={{ flex: 1 }}>
              <Select options={ON_FAIL_OPTIONS} />
            </Form.Item>
            <Form.Item name="enabled" label="启用" valuePropName="checked" style={{ width: 80 }}>
              <Switch />
            </Form.Item>
          </Space>

          {envelopeOn ? (
            <Alert
              type="success"
              showIcon
              style={{ marginBottom: 12 }}
              message="将自动发送标准信封"
              description={
                <Text style={{ fontSize: 12 }} code>
                  {`{"tenant_id","call_id","caller","callee","node_key","fetch_key","round","vars","ts"}`}
                </Text>
              }
            />
          ) : (
            <Form.Item
              name="body_template"
              label="Body 模板"
              tooltip="可用 {{call_id}} {{caller}} {{callee}} {{node_key}} {{fetch_key}} 以及已取到的变量"
              rules={[{ required: true, message: '关闭标准信封时必须填 Body 模板' }]}
            >
              <Input.TextArea rows={3} placeholder='{"phone":"{{callee}}","scene":"bill"}' />
            </Form.Item>
          )}

          <Form.Item name="headers_text" label="请求头（JSON）" tooltip="Authorization 等固定头；密钥请填下面的签名字段">
            <Input.TextArea rows={2} style={{ fontFamily: 'ui-monospace, Consolas, monospace', fontSize: 12 }} />
          </Form.Item>

          <Space style={{ display: 'flex' }} align="start">
            <Form.Item name="sign_mode" label="签名方式" style={{ width: 180 }}>
              <Select
                options={[
                  { value: 'hmac_sha256', label: 'HMAC-SHA256' },
                  { value: 'none', label: '不签名' },
                ]}
              />
            </Form.Item>
            <Form.Item
              name="sign_secret"
              label="签名密钥"
              tooltip={editing ? '留空表示不修改已保存的密钥' : '只写不读，入库 AES-256-GCM 加密'}
              style={{ flex: 1 }}
            >
              <Input.Password placeholder={editing?.has_secret ? '已配置，留空不修改' : '与对端约定的 shared secret'} />
            </Form.Item>
          </Space>

          <Form.Item name="var_map_text" label="出参映射（JSON）" tooltip="留空 {} 表示对端 vars 直接透传；否则按 $.vars.xxx → 变量名 映射">
            <Input.TextArea
              rows={3}
              style={{ fontFamily: 'ui-monospace, Consolas, monospace', fontSize: 12 }}
              placeholder='{"$.vars.due_amount":"due_amount"}'
            />
          </Form.Item>
        </Form>
      </Modal>

      <Modal
        open={!!testTarget}
        title={`测试调用 · ${testTarget?.name || ''}`}
        onCancel={() => setTestTarget(null)}
        onOk={() => void runTest()}
        okText="发起请求"
        confirmLoading={testing}
        width={640}
        footer={[
          <Button key="close" onClick={() => setTestTarget(null)}>
            关闭
          </Button>,
          <Button key="run" type="primary" loading={testing} onClick={() => void runTest()}>
            发起请求
          </Button>,
        ]}
      >
        <Alert
          type="info"
          showIcon
          style={{ marginBottom: 12 }}
          message="发真实请求，不产生真实呼叫"
          description="用于核对对端是否认这套信封、返回字段能否映射成变量。批量/失败统计请看通话日志。"
        />
        <Form form={testForm} layout="vertical">
          <Space style={{ display: 'flex' }} align="start">
            <Form.Item name="call_id" label="call_id" style={{ flex: 1 }}>
              <Input />
            </Form.Item>
            <Form.Item name="node_key" label="当前节点" style={{ width: 180 }}>
              <Input />
            </Form.Item>
          </Space>
          <Space style={{ display: 'flex' }} align="start">
            <Form.Item name="caller" label="主叫 caller" style={{ flex: 1 }}>
              <Input />
            </Form.Item>
            <Form.Item name="callee" label="被叫 callee" style={{ flex: 1 }}>
              <Input />
            </Form.Item>
          </Space>
        </Form>
        {testResult && (
          <>
            <Space style={{ marginBottom: 8 }}>
              {testResult.ok ? <Tag color="green">成功</Tag> : <Tag color="red">失败</Tag>}
              <Tag>耗时 {testResult.elapsed_ms}ms</Tag>
              {testResult.failed && <Tag color="orange">失败处理：{testResult.on_fail}</Tag>}
            </Space>
            {testResult.request && (
              <Text type="secondary" style={{ fontSize: 11 }}>
                请求：{JSON.stringify(testResult.request)}
              </Text>
            )}
            <Input.TextArea
              readOnly
              rows={10}
              style={{ fontFamily: 'ui-monospace, Consolas, monospace', fontSize: 12, marginTop: 6 }}
              value={JSON.stringify(
                {
                  vars: testResult.vars,
                  speak: testResult.speak,
                  action_hint: testResult.action_hint,
                  fallback_text: testResult.fallback_text,
                },
                null,
                2,
              )}
            />
          </>
        )}
      </Modal>
    </Card>
  )
}

const { Text } = Typography
