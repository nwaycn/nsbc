// Package varfetch 实现节点级变量取数（AI话术变量改造.md §4 / §5.3）。
//
// 为什么不是"通话前预加载"：银行/保险侧的值必须走到节点、带通话上下文
// （call_id / 主叫 / 被叫 / 当前节点 / 查询标记）才允许查，由对端决定返回什么。
//
// 为什么不是节点 action：session.RunFlowTurn 是「先 speak、后 applyFlowAction」，
// 取数挂在 action 上会晚一拍。所以取数是「播报前钩子」，由 session 在 speak 之前调用。
//
// 只支持同步返回：TTS 必须先有文本才能合成，异步结果进不了本轮对话（§4.7）。
package varfetch

import (
	"bytes"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"time"

	"event_client/ai_agent/internal/flow"
	"event_client/ai_agent/internal/pg"
)

// on_fail 取值（§4.2）
const (
	OnFailUseDefault   = "use_default"
	OnFailFallbackText = "fallback_text"
	OnFailHangup       = "hangup"
	OnFailTransfer     = "transfer"
)

const (
	defaultTimeoutMs = 1200
	defaultTTLSec    = 300
	maxFailsPerCall  = 2 // 连续失败达此数 → 本通熔断，后续节点不再等超时
)

// Bind — 节点上的一条取数声明（flow_nodes.meta_json.fetch[]，§4.5）
type Bind struct {
	Key          string   `json:"key"`
	EndpointID   int64    `json:"endpoint_id"`
	WaitMs       int      `json:"wait_ms"`
	OnFail       string   `json:"on_fail"`
	FallbackText string   `json:"fallback_text"`
	Deps         []string `json:"deps"`
}

// ParseBinds 从 meta_json 里解析 fetch[]。没有声明时返回 nil。
func ParseBinds(meta map[string]any) []Bind {
	if meta == nil {
		return nil
	}
	raw, ok := meta["fetch"]
	if !ok || raw == nil {
		return nil
	}
	list, ok := raw.([]any)
	if !ok {
		return nil
	}
	out := make([]Bind, 0, len(list))
	for _, item := range list {
		m, ok := item.(map[string]any)
		if !ok {
			continue
		}
		b := Bind{
			Key:          strOf(m, "key"),
			EndpointID:   int64(numOf(m, "endpoint_id")),
			WaitMs:       int(numOf(m, "wait_ms")),
			OnFail:       strOf(m, "on_fail"),
			FallbackText: strOf(m, "fallback_text"),
		}
		if deps, ok := m["deps"].([]any); ok {
			for _, d := range deps {
				if s, ok := d.(string); ok && s != "" {
					b.Deps = append(b.Deps, s)
				}
			}
		}
		if b.Key != "" && b.EndpointID > 0 {
			out = append(out, b)
		}
	}
	if len(out) == 0 {
		return nil
	}
	return out
}

// Req — 一次节点取数请求（对应 §4.3 信封字段）
type Req struct {
	TenantID   string
	CallID     string
	Caller     string
	Callee     string
	Direction  string
	ScenarioID string
	TemplateID int64
	NodeKey    string
	NodeName   string
	Round      int
	Vars       map[string]string // 当前已知变量（只读，供对端做二次判断）
	Binds      []Bind
}

// Result — 取数结果
type Result struct {
	Vars         map[string]string // 本次新取到的变量
	Speak        string            // 对端要求整句照读（优先级高于模板渲染）
	ActionHint   string            // hangup | transfer | ""
	FallbackText string            // 兜底句（on_fail=fallback_text 时用）
	OnFail       string            // 期望的失败动作
	Failed       bool              // 至少一个接口失败
	Elapsed      time.Duration
}

// EndpointStore — 接口定义的读取方（由 pg.VarFetchRepo 实现）
type EndpointStore interface {
	EndpointsByID(ctx context.Context, tenantID string, ids []int64) (map[int64]*pg.BizAPIEndpoint, error)
	EndpointSecret(ctx context.Context, tenantID string, endpointID int64) ([]byte, error)
}

// Fetcher — 取数执行器。并发安全，可全局单例。
type Fetcher struct {
	store  EndpointStore
	client *http.Client
	secret func([]byte) (string, error) // 解密签名密钥；nil 表示不支持签名

	mu    sync.Mutex
	cache map[string]cacheEntry
	fails map[string]int
}

type cacheEntry struct {
	vars         map[string]string
	speak        string
	actionHint   string
	fallbackText string
	expires      time.Time
}

// Option — 可选配置
type Option func(*Fetcher)

// WithSecretResolver 注入密钥解密函数（与 llm_profiles 同一主密钥）
func WithSecretResolver(f func([]byte) (string, error)) Option {
	return func(x *Fetcher) { x.secret = f }
}

// WithHTTPClient 替换 HTTP 客户端（测试用）
func WithHTTPClient(c *http.Client) Option {
	return func(x *Fetcher) { x.client = c }
}

// New 创建取数器
func New(store EndpointStore, opts ...Option) *Fetcher {
	f := &Fetcher{
		store:  store,
		client: &http.Client{},
		cache:  map[string]cacheEntry{},
		fails:  map[string]int{},
	}
	for _, o := range opts {
		o(f)
	}
	return f
}

// Fetch 按 binds 顺序取数（同节点多条按声明顺序串行，便于后一条引用前一条的结果）。
func (f *Fetcher) Fetch(ctx context.Context, req Req) (res Result) {
	res = Result{Vars: map[string]string{}}
	if len(req.Binds) == 0 {
		return res
	}
	start := time.Now()
	defer func() { res.Elapsed = time.Since(start) }()

	// 熔断：本通连续失败过多时，不再为后续节点付超时代价
	if f.circuitOpen(req.CallID) {
		res.Failed = true
		res.OnFail = OnFailFallbackText
		res.FallbackText = firstFallback(req.Binds)
		slog.Warn("varfetch circuit open", "call", req.CallID, "node", req.NodeKey)
		return res
	}

	ids := make([]int64, 0, len(req.Binds))
	for _, b := range req.Binds {
		ids = append(ids, b.EndpointID)
	}
	eps, err := f.store.EndpointsByID(ctx, req.TenantID, ids)
	if err != nil {
		slog.Warn("varfetch load endpoints failed", "call", req.CallID, "err", err)
		res.Failed = true
		res.OnFail = OnFailFallbackText
		res.FallbackText = firstFallback(req.Binds)
		return res
	}

	for _, b := range req.Binds {
		ep := eps[b.EndpointID]
		if ep == nil || !ep.Enabled {
			res.Failed = true
			res.OnFail = effectiveOnFail(b.OnFail, "")
			res.FallbackText = pickFallback(b, res.FallbackText)
			slog.Warn("varfetch endpoint missing", "call", req.CallID,
				"node", req.NodeKey, "key", b.Key, "endpoint", b.EndpointID)
			continue
		}
		// 通话内缓存：同节点重播不重复查询。
		// 必须连 speak/action_hint/fallback_text 一起恢复——否则 speak 固定话术
		// （vars 可为空）重播时会丢失，退回模板渲染播错内容。
		if e, ok := f.cacheGet(req.CallID, req.NodeKey, b.Key); ok {
			for k, val := range e.vars {
				res.Vars[k] = val
			}
			if e.speak != "" && res.Speak == "" {
				res.Speak = e.speak
			}
			if e.actionHint != "" && res.ActionHint == "" {
				res.ActionHint = e.actionHint
			}
			if e.fallbackText != "" && res.FallbackText == "" {
				res.FallbackText = e.fallbackText
			}
			continue
		}
		vars, body, err := f.callOne(ctx, req, b, *ep)
		if err != nil {
			res.Failed = true
			res.OnFail = effectiveOnFail(b.OnFail, ep.OnFail)
			res.FallbackText = pickFallback(b, res.FallbackText)
			f.bumpFail(req.CallID)
			slog.Warn("varfetch failed", "call", req.CallID, "node", req.NodeKey,
				"key", b.Key, "elapsed_ms", time.Since(start).Milliseconds(), "err", err)
			continue
		}
		f.resetFail(req.CallID)
		for k, val := range vars {
			res.Vars[k] = val
		}
		if body.Speak != nil && *body.Speak != "" && res.Speak == "" {
			res.Speak = *body.Speak
		}
		if body.ActionHint != nil && *body.ActionHint != "" && res.ActionHint == "" {
			res.ActionHint = *body.ActionHint
		}
		if body.FallbackText != "" && res.FallbackText == "" {
			res.FallbackText = body.FallbackText
		}
		ttl := body.TtlSec
		if ttl <= 0 {
			ttl = defaultTTLSec
		}
		var speak, actionHint string
		if body.Speak != nil {
			speak = *body.Speak
		}
		if body.ActionHint != nil {
			actionHint = *body.ActionHint
		}
		f.cachePut(req.CallID, req.NodeKey, b.Key, vars, speak, actionHint, body.FallbackText, time.Duration(ttl)*time.Second)
		slog.Info("varfetch ok", "call", req.CallID, "node", req.NodeKey,
			"key", b.Key, "vars", len(vars), "code", body.Code,
			"elapsed_ms", time.Since(start).Milliseconds())
	}
	return res
}

// =============================================================================
// 单接口调用
// =============================================================================

type envelope struct {
	TenantID   string            `json:"tenant_id"`
	CallID     string            `json:"call_id"`
	Caller     string            `json:"caller"`
	Callee     string            `json:"callee"`
	Direction  string            `json:"direction,omitempty"`
	ScenarioID string            `json:"scenario_id,omitempty"`
	TemplateID int64             `json:"template_id,omitempty"`
	NodeKey    string            `json:"node_key"`
	NodeName   string            `json:"node_name,omitempty"`
	FetchKey   string            `json:"fetch_key"`
	Round      int               `json:"round"`
	Vars       map[string]string `json:"vars,omitempty"`
	TS         int64             `json:"ts"`
}

type respBody struct {
	Code         int             `json:"code"`
	Message      string          `json:"message"`
	Vars         map[string]any  `json:"vars"`
	TtlSec       int             `json:"ttl_sec"`
	Speak        *string         `json:"speak"`
	FallbackText string          `json:"fallback_text"`
	ActionHint   *string         `json:"action_hint"`
	Raw          json.RawMessage `json:"-"`
}

func (f *Fetcher) callOne(ctx context.Context, req Req, b Bind, ep pg.BizAPIEndpoint) (map[string]string, *respBody, error) {
	wait := b.WaitMs
	if wait <= 0 {
		wait = int(ep.TimeoutMs)
	}
	if wait <= 0 {
		wait = defaultTimeoutMs
	}
	timeout := time.Duration(wait) * time.Millisecond
	attempts := int(ep.Retry) + 1
	var lastErr error
	for i := 0; i < attempts; i++ {
		if i > 0 {
			select {
			case <-ctx.Done():
				return nil, nil, ctx.Err()
			case <-time.After(200 * time.Millisecond):
			}
		}
		vars, body, err := f.doHTTP(ctx, timeout, req, b, ep)
		if err == nil {
			return vars, body, nil
		}
		lastErr = err
	}
	return nil, nil, lastErr
}

func (f *Fetcher) doHTTP(ctx context.Context, timeout time.Duration, req Req, b Bind, ep pg.BizAPIEndpoint) (map[string]string, *respBody, error) {
	ctx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()

	payload, err := f.buildBody(req, b, ep)
	if err != nil {
		return nil, nil, err
	}
	method := strings.ToUpper(strings.TrimSpace(ep.Method))
	if method == "" {
		method = http.MethodGet // 取数语义默认 GET（§3）
	}

	// GET/HEAD 不能带请求体：把信封（或 body_template 渲染结果）转成 query string。
	// 签名对象随之变为 query string；POST 仍对请求体字节签名（§3.4）。
	reqURL := ep.URL
	var bodyReader io.Reader
	var signPayload []byte
	if method == http.MethodGet || method == http.MethodHead {
		qs, err := jsonToQuery(payload)
		if err != nil {
			return nil, nil, err
		}
		if strings.Contains(reqURL, "?") {
			reqURL += "&" + qs
		} else {
			reqURL += "?" + qs
		}
		signPayload = []byte(qs)
	} else {
		bodyReader = bytes.NewReader(payload)
		signPayload = payload
	}

	hr, err := http.NewRequestWithContext(ctx, method, reqURL, bodyReader)
	if err != nil {
		return nil, nil, err
	}
	if bodyReader != nil {
		hr.Header.Set("Content-Type", "application/json")
	}
	for k, v := range ep.HeadersJSON {
		if s, ok := v.(string); ok && k != "" {
			hr.Header.Set(k, s)
		}
	}
	hr.Header.Set("X-Nsbc-Call-Id", req.CallID)

	if ep.SignMode == "hmac_sha256" {
		if err := f.sign(hr, signPayload, req, ep); err != nil {
			return nil, nil, err
		}
	}

	httpResp, err := f.client.Do(hr)
	if err != nil {
		return nil, nil, err
	}
	defer httpResp.Body.Close()
	raw, err := io.ReadAll(io.LimitReader(httpResp.Body, 1<<20))
	if err != nil {
		return nil, nil, err
	}
	if httpResp.StatusCode != http.StatusOK {
		return nil, nil, fmt.Errorf("http %d: %s", httpResp.StatusCode, trimStr(string(raw), 120))
	}
	var body respBody
	if err := json.Unmarshal(raw, &body); err != nil {
		return nil, nil, fmt.Errorf("bad json: %w", err)
	}
	if body.Code != 0 {
		return nil, nil, fmt.Errorf("code %d: %s", body.Code, trimStr(body.Message, 120))
	}
	vars := mapBodyVars(body.Vars, ep.VarMapJSON)
	// speak 非空（整句照读）时允许 vars 为空：合规声明类固定话术不依赖任何变量。
	// 其余情况空 vars 一律视为失败，避免静默播报空值。
	if len(vars) == 0 && (body.Speak == nil || *body.Speak == "") {
		return nil, nil, fmt.Errorf("empty vars")
	}
	return vars, &body, nil
}

// privateVarPrefix — 私有变量前缀：以它开头的变量只在本通话内使用，
// 永不发给第三方业务接口（AI话术变量接口对接.md §6.1）。
// 例：_risk_level / _internal_customer_id / _asr_noise_flag。
const privateVarPrefix = "_"

// publicVars 过滤出可外发的变量（去掉私有变量）。
// 全为私有变量时返回 nil，配合 omitempty 让信封里不出现 vars 字段。
func publicVars(in map[string]string) map[string]string {
	if len(in) == 0 {
		return nil
	}
	out := make(map[string]string, len(in))
	for k, v := range in {
		if strings.HasPrefix(k, privateVarPrefix) {
			continue
		}
		out[k] = v
	}
	if len(out) == 0 {
		return nil
	}
	return out
}

// buildBody — envelope=TRUE 走标准信封；FALSE 用 body_template（可引用当前变量）
func (f *Fetcher) buildBody(req Req, b Bind, ep pg.BizAPIEndpoint) ([]byte, error) {
	if !ep.Envelope && strings.TrimSpace(ep.BodyTemplate) != "" {
		// 模板里可用 {{call_id}} 这类内置名，也可用业务变量
		ctxVars := map[string]string{
			"call_id": req.CallID, "caller": req.Caller, "callee": req.Callee,
			"node_key": req.NodeKey, "fetch_key": b.Key,
			"tenant_id": req.TenantID, "scenario_id": req.ScenarioID,
			"round": strconv.Itoa(req.Round),
		}
		// 私有变量（_ 前缀）不外发：模板里写了 {{_xxx}} 也只会渲染成空
		for k, v := range publicVars(req.Vars) {
			ctxVars[k] = v
		}
		rendered := flow.RenderVars(ep.BodyTemplate, ctxVars)
		if !json.Valid([]byte(rendered)) {
			return nil, fmt.Errorf("body_template rendered to invalid json")
		}
		return []byte(rendered), nil
	}
	env := envelope{
		TenantID: req.TenantID, CallID: req.CallID, Caller: req.Caller, Callee: req.Callee,
		Direction: req.Direction, ScenarioID: req.ScenarioID, TemplateID: req.TemplateID,
		NodeKey: req.NodeKey, NodeName: req.NodeName, FetchKey: b.Key,
		Round: req.Round, Vars: publicVars(req.Vars), TS: time.Now().Unix(),
	}
	return json.Marshal(env)
}

// jsonToQuery 把信封 JSON 转成按 key 排序的 query string，供 GET 模式使用。
// 标量直接作为参数值；对象/数组（如 vars）整体作为 JSON 字符串参数值。
// 排序由 url.Values.Encode 保证，签名与对端校验都以该字符串为准（§3.4）。
func jsonToQuery(payload []byte) (string, error) {
	var m map[string]json.RawMessage
	if err := json.Unmarshal(payload, &m); err != nil {
		return "", fmt.Errorf("get mode: envelope is not a json object: %w", err)
	}
	vals := url.Values{}
	for k, raw := range m {
		s := strings.TrimSpace(string(raw))
		if s == "" || s == "null" {
			continue
		}
		if s[0] == '{' || s[0] == '[' {
			// 嵌套对象/数组整体透传为 JSON 字符串（对端再解析）
			vals.Set(k, s)
			continue
		}
		if s[0] == '"' {
			var sv string
			if err := json.Unmarshal(raw, &sv); err != nil {
				return "", fmt.Errorf("get mode: bad string field %q: %w", k, err)
			}
			vals.Set(k, sv)
			continue
		}
		vals.Set(k, s) // number / bool 原样
	}
	return vals.Encode(), nil
}

// sign — HMAC-SHA256(timestamp + "\n" + nonce + "\n" + payload)（§3.4）
// payload：POST = 请求体字节；GET = 已排序编码的 query string。
func (f *Fetcher) sign(hr *http.Request, payload []byte, req Req, ep pg.BizAPIEndpoint) error {
	if f.secret == nil {
		return fmt.Errorf("sign_mode=hmac_sha256 but no secret resolver")
	}
	enc, err := f.store.EndpointSecret(context.Background(), req.TenantID, ep.EndpointID)
	if err != nil {
		return fmt.Errorf("load secret: %w", err)
	}
	if len(enc) == 0 {
		return fmt.Errorf("sign secret empty")
	}
	secret, err := f.secret(enc)
	if err != nil {
		return fmt.Errorf("decrypt secret: %w", err)
	}
	ts := strconv.FormatInt(time.Now().Unix(), 10)
	nonce := fmt.Sprintf("%d-%s", time.Now().UnixNano(), req.CallID)
	mac := hmac.New(sha256.New, []byte(secret))
	mac.Write([]byte(ts + "\n" + nonce + "\n"))
	mac.Write(payload)
	hr.Header.Set("X-Nsbc-Timestamp", ts)
	hr.Header.Set("X-Nsbc-Nonce", nonce)
	hr.Header.Set("X-Nsbc-Signature", hex.EncodeToString(mac.Sum(nil)))
	return nil
}

// =============================================================================
// 出参映射
// =============================================================================

// mapBodyVars 按 var_map 把对端 JSON 映射成话术变量。
// var_map 为空时直接透传 vars（推荐：契约里对端直接给变量名）。
func mapBodyVars(in map[string]any, varMap map[string]any) map[string]string {
	out := map[string]string{}
	if len(in) == 0 {
		return out
	}
	if len(varMap) == 0 {
		for k, v := range in {
			out[k] = anyToStr(v)
		}
		return out
	}
	// {"$.vars.due":"due_amount"} 或 {"$.data.due":"due_amount"}
	root := map[string]any{"vars": in}
	for path, target := range varMap {
		name, ok := target.(string)
		if !ok || name == "" {
			continue
		}
		if name == "*" {
			for k, v := range in {
				out[k] = anyToStr(v)
			}
			continue
		}
		if v, ok := lookupPath(root, path); ok {
			out[name] = anyToStr(v)
		}
	}
	return out
}

func lookupPath(root map[string]any, path string) (any, bool) {
	p := strings.TrimSpace(path)
	p = strings.TrimPrefix(p, "$")
	p = strings.TrimPrefix(p, ".")
	if p == "" {
		return nil, false
	}
	var cur any = root
	for _, seg := range strings.Split(p, ".") {
		m, ok := cur.(map[string]any)
		if !ok {
			return nil, false
		}
		cur, ok = m[seg]
		if !ok {
			return nil, false
		}
	}
	return cur, true
}

func anyToStr(v any) string {
	switch t := v.(type) {
	case nil:
		return ""
	case string:
		return t
	case float64:
		return strconv.FormatFloat(t, 'f', -1, 64)
	case bool:
		return strconv.FormatBool(t)
	default:
		return fmt.Sprint(t)
	}
}

// =============================================================================
// 缓存 / 熔断 / 小工具
// =============================================================================

func (f *Fetcher) cacheKey(callID, nodeKey, key string) string {
	return callID + "|" + nodeKey + "|" + key
}

func (f *Fetcher) cacheGet(callID, nodeKey, key string) (cacheEntry, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	e, ok := f.cache[f.cacheKey(callID, nodeKey, key)]
	if !ok || time.Now().After(e.expires) {
		return cacheEntry{}, false
	}
	return e, true
}

func (f *Fetcher) cachePut(callID, nodeKey, key string, vars map[string]string, speak, actionHint, fallbackText string, ttl time.Duration) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.cache[f.cacheKey(callID, nodeKey, key)] = cacheEntry{
		vars:         vars,
		speak:        speak,
		actionHint:   actionHint,
		fallbackText: fallbackText,
		expires:      time.Now().Add(ttl),
	}
}

func (f *Fetcher) circuitOpen(callID string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.fails[callID] >= maxFailsPerCall
}

func (f *Fetcher) bumpFail(callID string) {
	f.mu.Lock()
	f.fails[callID]++
	f.mu.Unlock()
}

func (f *Fetcher) resetFail(callID string) {
	f.mu.Lock()
	delete(f.fails, callID)
	f.mu.Unlock()
}

// Release 通话结束时清理缓存与熔断计数（避免 map 无限增长）。
func (f *Fetcher) Release(callID string) {
	f.mu.Lock()
	defer f.mu.Unlock()
	delete(f.fails, callID)
	for k := range f.cache {
		if strings.HasPrefix(k, callID+"|") {
			delete(f.cache, k)
		}
	}
}

func effectiveOnFail(bind, ep string) string {
	if bind != "" {
		return bind
	}
	if ep != "" {
		return ep
	}
	return OnFailFallbackText
}

func pickFallback(b Bind, cur string) string {
	if cur != "" {
		return cur
	}
	return b.FallbackText
}

func firstFallback(binds []Bind) string {
	for _, b := range binds {
		if b.FallbackText != "" {
			return b.FallbackText
		}
	}
	return ""
}

func strOf(m map[string]any, key string) string {
	if s, ok := m[key].(string); ok {
		return s
	}
	return ""
}

func numOf(m map[string]any, key string) float64 {
	switch v := m[key].(type) {
	case float64:
		return v
	case int:
		return float64(v)
	case int64:
		return float64(v)
	case json.Number:
		f, _ := v.Float64()
		return f
	}
	return 0
}

func trimStr(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n] + "..."
}
