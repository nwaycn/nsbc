// Package pg — 51 张数据库表对应的 Go 结构体（JSON + pgx scan 友好）。
//
// 类型映射规则:
//
//	PostgreSQL            Go
//	───────────────────────────────────────────────
//	VARCHAR / TEXT         string              (非空)
//	VARCHAR / TEXT 可空    *string
//	INTEGER / BIGINT       int64
//	BIGSERIAL / SERIAL     int64               (自增主键)
//	NUMERIC(p,q)           float64
//	BOOLEAN                bool
//	TIMESTAMPTZ            time.Time           (非空)
//	TIMESTAMPTZ 可空       *time.Time
//	DATE                   time.Time / *time.Time
//	JSONB / JSON           map[string]any
//	TEXT[]                 []string
//	vector(1024)           []float32           (pgvector)
//	BYTEA                  []byte
//
// 所有可空字段（DDL 没写 NOT NULL 的）一律用指针类型，Scan 时 pgx 自动处理。
package pg

import "time"

// =============================================================================
// MODULE 1: 租户 & 用户 & API Key（5 表 + roles）
// =============================================================================

// Tenant — 表 tenants
type Tenant struct {
	TenantID      string     `json:"tenant_id"`
	Name          string     `json:"name"`
	DisplayName   *string    `json:"display_name,omitempty"`
	Industry      *string    `json:"industry,omitempty"`
	APIKey        string     `json:"api_key"`
	MaxConcurrent int64      `json:"max_concurrent"`
	SeatLimit     int64      `json:"seat_limit"`
	TimeZone      string     `json:"time_zone"`
	Locale        string     `json:"locale"`
	Enabled       bool       `json:"enabled"`
	Status        string     `json:"status"`
	Plan          string     `json:"plan"`
	TrialEndsAt   *time.Time `json:"trial_ends_at,omitempty"`
	SignedUpAt    *time.Time `json:"signed_up_at,omitempty"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// AdminUserDB — 表 admin_users（auth.AdminUser 的完整 DB 映射）
type AdminUserDB struct {
	UserID        int64      `json:"user_id"`
	Username      string     `json:"username"`
	Password      string     `json:"password"`
	Email         *string    `json:"email,omitempty"`
	Phone         *string    `json:"phone,omitempty"`
	DisplayName   *string    `json:"display_name,omitempty"`
	AvatarURL     *string    `json:"avatar_url,omitempty"`
	Role          string     `json:"role"`
	TenantID      *string    `json:"tenant_id,omitempty"`
	Department    *string    `json:"department,omitempty"`
	Status        string     `json:"status"`
	MustChangePW  bool       `json:"must_change_pw"`
	LastLogin     *time.Time `json:"last_login,omitempty"`
	LastLoginIP   *string    `json:"last_login_ip,omitempty"`
	LoginAttempts int64      `json:"login_attempts"`
	LockedUntil   *time.Time `json:"locked_until,omitempty"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// Role — 表 roles
type Role struct {
	RoleID      int64     `json:"role_id"`
	TenantID    *string   `json:"tenant_id,omitempty"`
	Code        string    `json:"code"`
	Name        string    `json:"name"`
	Description *string   `json:"description,omitempty"`
	Permissions []string  `json:"permissions"`
	Builtin     bool      `json:"builtin"`
	CreatedAt   time.Time `json:"created_at"`
	UpdatedAt   time.Time `json:"updated_at"`
}

// UserSessionDB — 表 user_sessions（auth.UserSession 的完整 DB 映射）
type UserSessionDB struct {
	SessionID        string         `json:"session_id"`
	UserID           int64          `json:"user_id"`
	TenantID         *string        `json:"tenant_id,omitempty"`
	DeviceInfo       map[string]any `json:"device_info"`
	AccessTokenHash  *string        `json:"access_token_hash,omitempty"`
	AccessExpiresAt  time.Time      `json:"access_expires_at"`
	RefreshExpiresAt *time.Time     `json:"refresh_expires_at,omitempty"`
	RevokedAt        *time.Time     `json:"revoked_at,omitempty"`
	RevokedReason    *string        `json:"revoked_reason,omitempty"`
	IP               *string        `json:"ip,omitempty"`
	UserAgent        *string        `json:"user_agent,omitempty"`
	CreatedAt        time.Time      `json:"created_at"`
}

// APIKey — 表 api_keys
type APIKey struct {
	KeyID      int64      `json:"key_id"`
	TenantID   string     `json:"tenant_id"`
	UserID     *int64     `json:"user_id,omitempty"`
	Name       *string    `json:"name,omitempty"`
	KeyHash    string     `json:"key_hash"`
	Last8Chars string     `json:"last_8_chars"`
	Scopes     []string   `json:"scopes"`
	Enabled    bool       `json:"enabled"`
	RateLimit  int64      `json:"rate_limit"`
	ExpiresAt  *time.Time `json:"expires_at,omitempty"`
	LastUsedAt *time.Time `json:"last_used_at,omitempty"`
	CreatedAt  time.Time  `json:"created_at"`
	UpdatedAt  time.Time  `json:"updated_at"`
}

// =============================================================================
// MODULE 2: 话术/技能/RAG（9 表）
// =============================================================================

// Skill — 表 skills
type Skill struct {
	SkillID             string    `json:"skill_id"`
	TenantID            *string   `json:"tenant_id,omitempty"`
	Name                string    `json:"name"`
	DisplayName         *string   `json:"display_name,omitempty"`
	Version             int64     `json:"version"`
	Description         *string   `json:"description,omitempty"`
	Category            *string   `json:"category,omitempty"`
	SystemPrompt        string    `json:"system_prompt"`
	TriggerWords        []string  `json:"trigger_words"`
	TriggerPattern      *string   `json:"trigger_pattern,omitempty"`
	OverflowCheckLLM    bool      `json:"overflow_check_llm"`
	TransferTo          *string   `json:"transfer_to,omitempty"`
	TransferToSkillID   *string   `json:"transfer_to_skill_id,omitempty"`
	ConfidenceThreshold float64   `json:"confidence_threshold"`
	Priority            int64     `json:"priority"`
	MaxDurationSec      int64     `json:"max_duration_sec"`
	Enabled             bool      `json:"enabled"`
	Origin              *string   `json:"origin,omitempty"` // manual | ai | imported
	CreatedByUserID     *int64    `json:"created_by_user_id,omitempty"`
	CreatedAt           time.Time `json:"created_at"`
	UpdatedAt           time.Time `json:"updated_at"`
}

// SkillVersion — 表 skill_versions
type SkillVersion struct {
	VersionID  int64          `json:"version_id"`
	SkillID    string         `json:"skill_id"`
	VersionNo  int64          `json:"version_no"`
	Snapshot   map[string]any `json:"snapshot"`
	ChangeLog  *string        `json:"change_log,omitempty"`
	ChangeType *string        `json:"change_type,omitempty"` // save | rollback
	CreatedBy  *int64         `json:"created_by,omitempty"`
	CreatedAt  time.Time      `json:"created_at"`
}

// Scenario — 表 scenarios
type Scenario struct {
	ScenarioID        string         `json:"scenario_id"`
	TenantID          string         `json:"tenant_id"`
	Name              string         `json:"name"`
	DisplayName       *string        `json:"display_name,omitempty"`
	Description       *string        `json:"description,omitempty"`
	Kind              string         `json:"kind"`
	Mode              string         `json:"mode"`
	Version           int64          `json:"version"`
	Greeting          *string        `json:"greeting,omitempty"`
	Skills            []any          `json:"skills"`
	DefaultSkillID    *string        `json:"default_skill_id,omitempty"`
	FallbackSkillID   *string        `json:"fallback_skill_id,omitempty"`
	DefaultLineGroup  *string        `json:"default_line_group,omitempty"`
	KnowledgeBaseID   *string        `json:"knowledge_base_id,omitempty"`
	SafetyConfig      map[string]any `json:"safety_config"`
	SilenceTimeoutSec int64          `json:"silence_timeout_sec"`
	MaxTurns          int64          `json:"max_turns"`
	EndSkillID        *string        `json:"end_skill_id,omitempty"`
	BizCategory       *string        `json:"biz_category,omitempty"`
	BizGrade          *string        `json:"biz_grade,omitempty"`
	FlowTemplateID    *int64         `json:"flow_template_id,omitempty"`
	Enabled           bool           `json:"enabled"`
	CreatedByUserID   *int64         `json:"created_by_user_id,omitempty"`
	CreatedAt         time.Time      `json:"created_at"`
	UpdatedAt         time.Time      `json:"updated_at"`
}

// BizType — 表 biz_types（业务类型字典：level=1 大类，level=2 细分）
type BizType struct {
	BizID     string    `json:"biz_id"`
	TenantID  string    `json:"tenant_id"`
	Name      string    `json:"name"`
	ParentID  *string   `json:"parent_id,omitempty"`
	Level     int64     `json:"level"`
	Code      *string   `json:"code,omitempty"`
	SortOrder int64     `json:"sort_order"`
	Enabled   bool      `json:"enabled"`
	Remark    *string   `json:"remark,omitempty"`
	CreatedAt time.Time `json:"created_at"`
	UpdatedAt time.Time `json:"updated_at"`
}

// ScenarioVersion — 表 scenario_versions
type ScenarioVersion struct {
	VersionID  int64          `json:"version_id"`
	ScenarioID string         `json:"scenario_id"`
	VersionNo  int64          `json:"version_no"`
	Snapshot   map[string]any `json:"snapshot"`
	ChangeLog  *string        `json:"change_log,omitempty"`
	CreatedBy  *int64         `json:"created_by,omitempty"`
	CreatedAt  time.Time      `json:"created_at"`
}

// PhraseLibrary — 表 phrase_libraries
type PhraseLibrary struct {
	PhraseID   int64     `json:"phrase_id"`
	TenantID   string    `json:"tenant_id"`
	ScenarioID *string   `json:"scenario_id,omitempty"`
	Category   string    `json:"category"`
	Phrase     string    `json:"phrase"`
	Weight     int64     `json:"weight"`
	Enabled    bool      `json:"enabled"`
	CreatedAt  time.Time `json:"created_at"`
	UpdatedAt  time.Time `json:"updated_at"`
}

// KnowledgeBase — 表 knowledge_bases
type KnowledgeBase struct {
	KBID           string     `json:"kb_id"`
	TenantID       string     `json:"tenant_id"`
	ScenarioID     *string    `json:"scenario_id,omitempty"` // 归属话术（空=平台公共库）
	Name           string     `json:"name"`
	Description    *string    `json:"description,omitempty"`
	Category       *string    `json:"category,omitempty"`
	EmbeddingModel string     `json:"embedding_model"`
	ChunkSize      int64      `json:"chunk_size"`
	ChunkOverlap   int64      `json:"chunk_overlap"`
	ChunkCount     int64      `json:"chunk_count"`
	DocCount       int64      `json:"doc_count"`
	IndexStatus    string     `json:"index_status"`
	LastIndexedAt  *time.Time `json:"last_indexed_at,omitempty"`
	IndexError     *string    `json:"index_error,omitempty"`
	Enabled        bool       `json:"enabled"`
	CreatedAt      time.Time  `json:"created_at"`
	UpdatedAt      time.Time  `json:"updated_at"`
}

// KnowledgeDocument — 表 knowledge_documents
type KnowledgeDocument struct {
	DocID       int64          `json:"doc_id"`
	KBID        string         `json:"kb_id"`
	Title       string         `json:"title"`
	SourceType  string         `json:"source_type"`
	SourceURL   *string        `json:"source_url,omitempty"`
	MimeType    *string        `json:"mime_type,omitempty"`
	FileSize    *int64         `json:"file_size,omitempty"`
	ContentHash *string        `json:"content_hash,omitempty"`
	Content     *string        `json:"content,omitempty"`
	Metadata    map[string]any `json:"metadata"`
	ChunkCount  int64          `json:"chunk_count"`
	IndexStatus string         `json:"index_status"`
	IndexError  *string        `json:"index_error,omitempty"`
	IndexedAt   *time.Time     `json:"indexed_at,omitempty"`
	UpdatedBy   *int64         `json:"updated_by,omitempty"`
	CreatedAt   time.Time      `json:"created_at"`
	UpdatedAt   time.Time      `json:"updated_at"`
}

// KnowledgeChunk — 表 knowledge_chunks
type KnowledgeChunk struct {
	ChunkID   int64          `json:"chunk_id"`
	KBID      string         `json:"kb_id"`
	DocID     *int64         `json:"doc_id,omitempty"`
	ChunkSeq  *int64         `json:"chunk_seq,omitempty"`
	Content   string         `json:"content"`
	Metadata  map[string]any `json:"metadata"`
	Embedding []float32      `json:"embedding,omitempty"`
	CreatedAt time.Time      `json:"created_at"`
}

// KnowledgeQuestion — 表 knowledge_questions
type KnowledgeQuestion struct {
	KQID       int64     `json:"kq_id"`
	KBID       string    `json:"kb_id"`
	Question   string    `json:"question"`
	Answer     string    `json:"answer"`
	Keywords   []string  `json:"keywords"`
	Hits       int64     `json:"hits"`
	GoodAnswer int64     `json:"good_answer"`
	BadAnswer  int64     `json:"bad_answer"`
	Origin     *string   `json:"origin,omitempty"` // manual | ai | imported
	UpdatedBy  *int64    `json:"updated_by,omitempty"`
	CreatedAt  time.Time `json:"created_at"`
	UpdatedAt  time.Time `json:"updated_at"`
}

// =============================================================================
// MODULE 3: 线路/SIP/号码（6 表）
// =============================================================================

// Trunk — 表 trunks
type Trunk struct {
	TrunkID       string     `json:"trunk_id"`
	TenantID      string     `json:"tenant_id"`
	Name          string     `json:"name"`
	Provider      *string    `json:"provider,omitempty"`
	IP            *string    `json:"ip,omitempty"`
	Port          int64      `json:"port"`
	Transport     string     `json:"transport"`
	Username      *string    `json:"username,omitempty"`
	AuthPassword  *string    `json:"auth_password,omitempty"`
	CallerIDPool  []string   `json:"caller_id_pool"`
	MaxConcurrent int64      `json:"max_concurrent"`
	Registered    bool       `json:"registered"`
	LastRegister  *time.Time `json:"last_register,omitempty"`
	Enabled       bool       `json:"enabled"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// TrunkStat — 表 trunk_stats（复合主键 trunk_id + stat_time）
type TrunkStat struct {
	TrunkID         string    `json:"trunk_id"`
	StatTime        time.Time `json:"stat_time"`
	ConcurrentCalls int64     `json:"concurrent_calls"`
	CallsInbound    int64     `json:"calls_inbound"`
	CallsOutbound   int64     `json:"calls_outbound"`
	DurationSeconds int64     `json:"duration_seconds"`
	ASRSeconds      int64     `json:"asr_seconds"`
	TTSSeconds      int64     `json:"tts_seconds"`
	PDDMsAvg        int64     `json:"pdd_ms_avg"`
	RtLossPct       float64   `json:"rtp_loss_pct"`
	CreatedAt       time.Time `json:"created_at"`
}

// LineGroup — 表 line_groups
type LineGroup struct {
	GroupID          string    `json:"group_id"`
	TenantID         string    `json:"tenant_id"`
	Name             string    `json:"name"`
	RouteGroup       *string   `json:"route_group,omitempty"`
	TrunkIDs         []string  `json:"trunk_ids"`
	ConcurrentLimit  int64     `json:"concurrent_limit"`
	MaxSharePerTrunk int64     `json:"max_share_per_trunk"`
	Strategy         string    `json:"strategy"`
	Enabled          bool      `json:"enabled"`
	CreatedAt        time.Time `json:"created_at"`
	UpdatedAt        time.Time `json:"updated_at"`
}

// CarrierRoute — 表 carrier_routes
type CarrierRoute struct {
	RouteID   string    `json:"route_id"`
	TenantID  string    `json:"tenant_id"`
	Name      string    `json:"name"`
	Pattern   string    `json:"pattern"`
	LineGroup string    `json:"line_group"`
	Priority  int64     `json:"priority"`
	Direction string    `json:"direction"`
	Enabled   bool      `json:"enabled"`
	HitCount  int64     `json:"hit_count"`
	CreatedAt time.Time `json:"created_at"`
	UpdatedAt time.Time `json:"updated_at"`
}

// PhoneNumber — 表 phone_numbers
type PhoneNumber struct {
	NumberID  int64      `json:"number_id"`
	TenantID  string     `json:"tenant_id"`
	Phone     string     `json:"phone"`
	Type      string     `json:"type"`
	Carrier   *string    `json:"carrier,omitempty"`
	TrunkID   *string    `json:"trunk_id,omitempty"`
	LineGroup *string    `json:"line_group,omitempty"`
	Purpose   *string    `json:"purpose,omitempty"`
	InUse     bool       `json:"in_use"`
	Status    string     `json:"status"`
	ExpiresAt *time.Time `json:"expires_at,omitempty"`
	CreatedAt time.Time  `json:"created_at"`
}

// SIPCredential — 表 sip_credentials
type SIPCredential struct {
	SIPID        int64      `json:"sip_id"`
	TenantID     string     `json:"tenant_id"`
	TrunkID      *string    `json:"trunk_id,omitempty"`
	Username     string     `json:"username"`
	Password     string     `json:"password"`
	Domain       *string    `json:"domain,omitempty"`
	Proxy        *string    `json:"proxy,omitempty"`
	Registered   bool       `json:"registered"`
	LastRegister *time.Time `json:"last_register,omitempty"`
	Enabled      bool       `json:"enabled"`
	CreatedAt    time.Time  `json:"created_at"`
	UpdatedAt    time.Time  `json:"updated_at"`
}

// =============================================================================
// MODULE 4: 会话/对话（6 表）
// =============================================================================

// AgentSession — 表 agent_sessions
type AgentSession struct {
	SessionID         string     `json:"session_id"`
	TenantID          string     `json:"tenant_id"`
	CallID            string     `json:"call_id"`
	ScenarioID        *string    `json:"scenario_id,omitempty"`
	Direction         string     `json:"direction"`
	OriginNumber      *string    `json:"origin_number,omitempty"`
	Destination       *string    `json:"destination,omitempty"`
	LineGroup         *string    `json:"line_group,omitempty"`
	TrunkID           *string    `json:"trunk_id,omitempty"`
	Status            string     `json:"status"`
	StartAt           time.Time  `json:"start_at"`
	EndAt             *time.Time `json:"end_at,omitempty"`
	DurationMS        int64      `json:"duration_ms"`
	HoldMS            int64      `json:"hold_ms"`
	SilenceMS         int64      `json:"silence_ms"`
	InterruptCount    int64      `json:"interrupt_count"`
	TransferredTo     *string    `json:"transferred_to,omitempty"`
	TransferReason    *string    `json:"transfer_reason,omitempty"`
	IntentLevel       *string    `json:"intent_level,omitempty"`
	FinalIntent       *string    `json:"final_intent,omitempty"`
	Badcase           bool       `json:"badcase"`
	TerminationReason *string    `json:"termination_reason,omitempty"`
	ASRProvider       *string    `json:"asr_provider,omitempty"`
	LLMProvider       *string    `json:"llm_provider,omitempty"`
	TTSProvider       *string    `json:"tts_provider,omitempty"`
	ContactID         *int64     `json:"contact_id,omitempty"`
	CampaignID        *string    `json:"campaign_id,omitempty"`
	CreatedAt         time.Time  `json:"created_at"`
}

// AgentSessionEvent — 表 agent_session_events
type AgentSessionEvent struct {
	EventID   int64          `json:"event_id"`
	SessionID string         `json:"session_id"`
	TenantID  string         `json:"tenant_id"`
	CallID    string         `json:"call_id"`
	Seq       int64          `json:"seq"`
	EventType string         `json:"event_type"`
	Leg       *string        `json:"leg,omitempty"`
	Data      map[string]any `json:"data"`
	CreatedAt time.Time      `json:"created_at"`
}

// CallLog — 表 call_logs
type CallLog struct {
	LogID        int64     `json:"log_id"`
	SessionID    string    `json:"session_id"`
	TenantID     string    `json:"tenant_id"`
	CallID       string    `json:"call_id"`
	Seq          int64     `json:"seq"`
	Leg          string    `json:"leg"`
	Direction    *string   `json:"direction,omitempty"`
	AudioText    *string   `json:"audio_text,omitempty"`
	LLMReply     *string   `json:"llm_reply,omitempty"`
	TTSText      *string   `json:"tts_text,omitempty"`
	SkillID      *string   `json:"skill_id,omitempty"`
	Intent       *string   `json:"intent,omitempty"`
	Confidence   *float64  `json:"confidence,omitempty"`
	DurationMS   *int64    `json:"duration_ms,omitempty"`
	LLMLatencyMS *int64    `json:"llm_latency_ms,omitempty"`
	TTSLatencyMS *int64    `json:"tts_latency_ms,omitempty"`
	ASRLatencyMS *int64    `json:"asr_latency_ms,omitempty"`
	AudioURL     *string   `json:"audio_url,omitempty"`
	CreatedAt    time.Time `json:"created_at"`
}

// ASRSegment — 表 asr_segments
type ASRSegment struct {
	SegID      int64     `json:"seg_id"`
	SessionID  string    `json:"session_id"`
	Seq        int64     `json:"seq"`
	Leg        string    `json:"leg"`
	StartMS    int64     `json:"start_ms"`
	EndMS      int64     `json:"end_ms"`
	Text       string    `json:"text"`
	Confidence *float64  `json:"confidence,omitempty"`
	Language   string    `json:"language"`
	IsFinal    bool      `json:"is_final"`
	CreatedAt  time.Time `json:"created_at"`
}

// LLMMessage — 表 llm_messages
type LLMMessage struct {
	MsgID            int64          `json:"msg_id"`
	SessionID        string         `json:"session_id"`
	Seq              int64          `json:"seq"`
	Role             string         `json:"role"`
	SkillID          *string        `json:"skill_id,omitempty"`
	PromptTokens     *int64         `json:"prompt_tokens,omitempty"`
	CompletionTokens *int64         `json:"completion_tokens,omitempty"`
	TotalTokens      *int64         `json:"total_tokens,omitempty"`
	LatencyMS        *int64         `json:"latency_ms,omitempty"`
	ModelName        *string        `json:"model_name,omitempty"`
	Temperature      *float64       `json:"temperature,omitempty"`
	Content          string         `json:"content"`
	ToolCalls        map[string]any `json:"tool_calls,omitempty"`
	CreatedAt        time.Time      `json:"created_at"`
}

// IntentResult — 表 intent_results
type IntentResult struct {
	IntentID          int64          `json:"intent_id"`
	SessionID         string         `json:"session_id"`
	TenantID          string         `json:"tenant_id"`
	CallID            string         `json:"call_id"`
	Seq               int64          `json:"seq"`
	IntentLabel       string         `json:"intent_label"`
	Confidence        float64        `json:"confidence"`
	SkillID           *string        `json:"skill_id,omitempty"`
	ScenarioID        *string        `json:"scenario_id,omitempty"`
	LLMText           *string        `json:"llm_text,omitempty"`
	ExtractedEntities map[string]any `json:"extracted_entities"`
	ActionTaken       *string        `json:"action_taken,omitempty"`
	ActionDest        *string        `json:"action_dest,omitempty"`
	CreatedAt         time.Time      `json:"created_at"`
}

// =============================================================================
// MODULE 5: 外呼任务/号码/调度（5 表）
// =============================================================================

// Campaign — 表 campaigns
type Campaign struct {
	CampaignID        string     `json:"campaign_id"`
	TenantID          string     `json:"tenant_id"`
	Name              string     `json:"name"`
	DisplayName       *string    `json:"display_name,omitempty"`
	ScenarioID        *string    `json:"scenario_id,omitempty"` // M6 起可为空（改用 flow_template_id）
	FlowTemplateID    *int64     `json:"flow_template_id,omitempty"`
	NumberGroupID     *string    `json:"number_group_id,omitempty"`
	LineGroup         string     `json:"line_group"`
	ConcurrentLimit   int64      `json:"concurrent_limit"`
	CallerID          *string    `json:"caller_id,omitempty"`
	CallerIDPool      []string   `json:"caller_id_pool"`
	Status            string     `json:"status"`
	Priority          int64      `json:"priority"`
	TotalCount        int64      `json:"total_count"`
	DialedCount       int64      `json:"dialed_count"`
	ConnectedCount    int64      `json:"connected_count"`
	SuccessCount      int64      `json:"success_count"`
	FailureCount      int64      `json:"failure_count"`
	AnswerRate        float64    `json:"answer_rate"`
	IntentA           int64      `json:"intent_a"`
	IntentB           int64      `json:"intent_b"`
	IntentC           int64      `json:"intent_c"`
	IntentD           int64      `json:"intent_d"`
	IntentE           int64      `json:"intent_e"`
	TimeWindowStart   *string    `json:"time_window_start,omitempty"`
	TimeWindowEnd     *string    `json:"time_window_end,omitempty"`
	VoicemailStrategy *string    `json:"voicemail_strategy,omitempty"`
	DNCEnabled        bool       `json:"dnc_enabled"`
	RetryMaxAttempts  int64      `json:"retry_max_attempts"`
	RetryIntervalsMin *string    `json:"retry_intervals_min,omitempty"`
	ScheduledAt       *time.Time `json:"scheduled_at,omitempty"`
	StartedAt         *time.Time `json:"started_at,omitempty"`
	FinishedAt        *time.Time `json:"finished_at,omitempty"`
	CreatedByUserID   *int64     `json:"created_by_user_id,omitempty"`
	CreatedAt         time.Time  `json:"created_at"`
	UpdatedAt         time.Time  `json:"updated_at"`
}

// CampaignSchedule — 表 campaign_schedules
type CampaignSchedule struct {
	ScheduleID       string     `json:"schedule_id"`
	CampaignID       string     `json:"campaign_id"`
	ScheduleType     string     `json:"schedule_type"`
	ScheduledAt      *time.Time `json:"scheduled_at,omitempty"`
	CronExpression   *string    `json:"cron_expression,omitempty"`
	RetryOnFail      bool       `json:"retry_on_fail"`
	RetryMax         int64      `json:"retry_max"`
	RetryIntervalMin int64      `json:"retry_interval_min"`
	WindowStartHour  int64      `json:"window_start_hour"`
	WindowEndHour    int64      `json:"window_end_hour"`
	Enabled          bool       `json:"enabled"`
	LastRunAt        *time.Time `json:"last_run_at,omitempty"`
	NextRunAt        *time.Time `json:"next_run_at,omitempty"`
	CreatedAt        time.Time  `json:"created_at"`
	UpdatedAt        time.Time  `json:"updated_at"`
}

// CallRule — 表 call_rules
type CallRule struct {
	RuleID            int64     `json:"rule_id"`
	TenantID          string    `json:"tenant_id"`
	CampaignID        *string   `json:"campaign_id,omitempty"`
	Name              string    `json:"name"`
	RetryMax          int64     `json:"retry_max"`
	RetryIntervalsMin *int64    `json:"retry_intervals_min,omitempty"`
	CallAfterDNC      bool      `json:"call_after_dnc"`
	CallBlockedHours  []string  `json:"call_blocked_hours"`
	Timezone          string    `json:"timezone"`
	Enabled           bool      `json:"enabled"`
	CreatedAt         time.Time `json:"created_at"`
	UpdatedAt         time.Time `json:"updated_at"`
}

// NumberRecordDB — 表 number_records（campaign.NumberRecord 的完整 DB 映射）
type NumberRecordDB struct {
	RecordID       int64          `json:"record_id"`
	CampaignID     string         `json:"campaign_id"`
	Phone          string         `json:"phone"`
	Name           *string        `json:"name,omitempty"`
	Company        *string        `json:"company,omitempty"`
	Title          *string        `json:"title,omitempty"`
	Email          *string        `json:"email,omitempty"`
	ExtJSON        map[string]any `json:"ext_json"`
	Status         string         `json:"status"`
	Attempt        int64          `json:"attempt"`
	MaxAttempts    int64          `json:"max_attempts"`
	LastDialAt     *time.Time     `json:"last_dial_at,omitempty"`
	NextDialAt     *time.Time     `json:"next_dial_at,omitempty"`
	LastResult     *string        `json:"last_result,omitempty"`
	DurationMS     int64          `json:"duration_ms"`
	SessionID      *string        `json:"session_id,omitempty"`
	IntentLabel    *string        `json:"intent_label,omitempty"`
	CallBackNeeded bool           `json:"call_back_needed"`
	CreatedAt      time.Time      `json:"created_at"`
	UpdatedAt      time.Time      `json:"updated_at"`
}

// ImportTask — 表 import_tasks
type ImportTask struct {
	ImportID    int64     `json:"import_id"`
	TenantID    string    `json:"tenant_id"`
	CampaignID  *string   `json:"campaign_id,omitempty"`
	Filename    string    `json:"filename"`
	Format      string    `json:"format"`
	TotalRows   int64     `json:"total_rows"`
	SuccessRows int64     `json:"success_rows"`
	FailedRows  int64     `json:"failed_rows"`
	Status      string    `json:"status"`
	ErrorMsg    *string   `json:"error_msg,omitempty"`
	CreatedBy   *int64    `json:"created_by,omitempty"`
	CreatedAt   time.Time `json:"created_at"`
}

// =============================================================================
// MODULE 6: 质量/Badcase（3 表）
// =============================================================================

// BoundaryEvent — 表 boundary_events（注意: boundary 包也有同名 domain struct，此处是 DB 层）
type BoundaryEvent struct {
	EventID      int64          `json:"event_id"`
	SessionID    string         `json:"session_id"`
	TenantID     string         `json:"tenant_id"`
	CallID       string         `json:"call_id"`
	BoundaryType string         `json:"boundary_type"`
	Severity     string         `json:"severity"`
	Details      map[string]any `json:"details"`
	Action       string         `json:"action"`
	ActionDest   string         `json:"action_dest"`
	OriginalText string         `json:"original_text"`
	SafeText     string         `json:"safe_text"`
	RuleID       string         `json:"rule_id"`
	CreatedAt    time.Time      `json:"created_at"`
}

// Badcase — 表 badcases
type Badcase struct {
	BadcaseID     int64      `json:"badcase_id"`
	SessionID     string     `json:"session_id"`
	TenantID      string     `json:"tenant_id"`
	CallID        string     `json:"call_id"`
	Category      string     `json:"category"`
	Severity      string     `json:"severity"`
	AgentReply    *string    `json:"agent_reply,omitempty"`
	CustomerText  *string    `json:"customer_text,omitempty"`
	ExpectedReply *string    `json:"expected_reply,omitempty"`
	RootCause     *string    `json:"root_cause,omitempty"`
	FixSuggestion *string    `json:"fix_suggestion,omitempty"`
	FixApplied    bool       `json:"fix_applied"`
	Status        string     `json:"status"`
	AssigneeID    *int64     `json:"assignee_id,omitempty"`
	ReviewerID    *int64     `json:"reviewer_id,omitempty"`
	ReviewedAt    *time.Time `json:"reviewed_at,omitempty"`
	ClosedAt      *time.Time `json:"closed_at,omitempty"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// BadcaseComment — 表 badcase_comments
type BadcaseComment struct {
	CommentID int64     `json:"comment_id"`
	BadcaseID int64     `json:"badcase_id"`
	UserID    *int64    `json:"user_id,omitempty"`
	Content   string    `json:"content"`
	Kind      string    `json:"kind"`
	CreatedAt time.Time `json:"created_at"`
}

// =============================================================================
// MODULE 7: 客户/线索（3 表）
// =============================================================================

// Contact — 表 contacts
type Contact struct {
	ContactID     int64      `json:"contact_id"`
	TenantID      string     `json:"tenant_id"`
	Phone         *string    `json:"phone,omitempty"`
	Name          *string    `json:"name,omitempty"`
	Company       *string    `json:"company,omitempty"`
	Title         *string    `json:"title,omitempty"`
	Email         *string    `json:"email,omitempty"`
	Address       *string    `json:"address,omitempty"`
	Source        *string    `json:"source,omitempty"`
	SourceRef     *string    `json:"source_ref,omitempty"`
	Tags          []string   `json:"tags"`
	Interest      string     `json:"interest"`
	LastContactAt *time.Time `json:"last_contact_at,omitempty"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// ContactGroup — 表 contact_groups
type ContactGroup struct {
	GroupID     int64          `json:"group_id"`
	TenantID    string         `json:"tenant_id"`
	Name        string         `json:"name"`
	Description *string        `json:"description,omitempty"`
	Rule        map[string]any `json:"rule,omitempty"`
	CreatedAt   time.Time      `json:"created_at"`
	UpdatedAt   time.Time      `json:"updated_at"`
}

// LeadRecord — 表 lead_records
type LeadRecord struct {
	LeadID           int64     `json:"lead_id"`
	TenantID         string    `json:"tenant_id"`
	SessionID        *string   `json:"session_id,omitempty"`
	ContactID        *int64    `json:"contact_id,omitempty"`
	IntentLabel      string    `json:"intent_label"`
	InterestLevel    *string   `json:"interest_level,omitempty"`
	ContactMethod    *string   `json:"contact_method,omitempty"`
	ProductMentioned *string   `json:"product_mentioned,omitempty"`
	PriceRange       *string   `json:"price_range,omitempty"`
	FollowUpNeeded   bool      `json:"follow_up_needed"`
	FollowUpNotes    *string   `json:"follow_up_notes,omitempty"`
	Status           string    `json:"status"`
	CreatedAt        time.Time `json:"created_at"`
	UpdatedAt        time.Time `json:"updated_at"`
}

// =============================================================================
// MODULE 8: Provider/模型（4 表）
// =============================================================================

// LLMModel — 表 llm_models
type LLMModel struct {
	ModelID         string    `json:"model_id"`
	TenantID        *string   `json:"tenant_id,omitempty"`
	Provider        string    `json:"provider"`
	Name            string    `json:"name"`
	DisplayName     *string   `json:"display_name,omitempty"`
	ModelCode       string    `json:"model_code"`
	ContextLen      int64     `json:"context_len"`
	CostPer1KTokens float64   `json:"cost_per_1k_tokens"`
	LatencyMsAvg    int64     `json:"latency_ms_avg"`
	Enabled         bool      `json:"enabled"`
	Capabilities    []string  `json:"capabilities"`
	CreatedAt       time.Time `json:"created_at"`
	UpdatedAt       time.Time `json:"updated_at"`
}

// ASRModel — 表 asr_models
type ASRModel struct {
	ModelID      string    `json:"model_id"`
	TenantID     *string   `json:"tenant_id,omitempty"`
	Provider     string    `json:"provider"`
	Name         string    `json:"name"`
	ModelCode    string    `json:"model_code"`
	Languages    []string  `json:"languages"`
	CostPer1KSec float64   `json:"cost_per_1k_sec"`
	Enabled      bool      `json:"enabled"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}

// TTSModel — 表 tts_models
type TTSModel struct {
	ModelID      string    `json:"model_id"`
	TenantID     *string   `json:"tenant_id,omitempty"`
	Provider     string    `json:"provider"`
	Name         string    `json:"name"`
	VoiceCode    string    `json:"voice_code"`
	SampleRate   int64     `json:"sample_rate"`
	Codec        string    `json:"codec"`
	CostPer1KSec float64   `json:"cost_per_1k_sec"`
	Enabled      bool      `json:"enabled"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}

// ProviderCredential — 表 provider_credentials
type ProviderCredential struct {
	CredID    int64          `json:"cred_id"`
	TenantID  string         `json:"tenant_id"`
	Provider  string         `json:"provider"`
	APIKey    string         `json:"api_key"`
	APISecret *string        `json:"api_secret,omitempty"`
	BaseURL   *string        `json:"base_url,omitempty"`
	Extra     map[string]any `json:"extra"`
	Enabled   bool           `json:"enabled"`
	CreatedAt time.Time      `json:"created_at"`
	UpdatedAt time.Time      `json:"updated_at"`
}

// =============================================================================
// MODULE 9: 报表/计费/限流（5 表）
// =============================================================================

// HourlyStat — 表 hourly_stats
type HourlyStat struct {
	StatID              int64     `json:"stat_id"`
	TenantID            string    `json:"tenant_id"`
	StatHour            time.Time `json:"stat_hour"`
	SessionsTotal       int64     `json:"sessions_total"`
	SessionsInbound     int64     `json:"sessions_inbound"`
	SessionsOutbound    int64     `json:"sessions_outbound"`
	SessionsConnected   int64     `json:"sessions_connected"`
	SessionsTransferred int64     `json:"sessions_transferred"`
	SessionsBadcase     int64     `json:"sessions_badcase"`
	TotalDurationMS     int64     `json:"total_duration_ms"`
	AvgDurationMS       int64     `json:"avg_duration_ms"`
	ConnectRate         float64   `json:"connect_rate"`
	IntentA             int64     `json:"intent_a"`
	IntentB             int64     `json:"intent_b"`
	IntentC             int64     `json:"intent_c"`
	IntentD             int64     `json:"intent_d"`
	IntentE             int64     `json:"intent_e"`
	BoundaryTriggers    int64     `json:"boundary_triggers"`
	LLMTokensTotal      int64     `json:"llm_tokens_total"`
	ASRSecondsTotal     int64     `json:"asr_seconds_total"`
	TTSSecondsTotal     int64     `json:"tts_seconds_total"`
	CostTotal           float64   `json:"cost_total"`
	CreatedAt           time.Time `json:"created_at"`
}

// DailyStat — 表 daily_stats
type DailyStat struct {
	StatID              int64     `json:"stat_id"`
	TenantID            string    `json:"tenant_id"`
	StatDate            time.Time `json:"stat_date"`
	SessionsTotal       int64     `json:"sessions_total"`
	SessionsInbound     int64     `json:"sessions_inbound"`
	SessionsOutbound    int64     `json:"sessions_outbound"`
	SessionsConnected   int64     `json:"sessions_connected"`
	SessionsTransferred int64     `json:"sessions_transferred"`
	SessionsBadcase     int64     `json:"sessions_badcase"`
	TotalDurationMS     int64     `json:"total_duration_ms"`
	AvgDurationMS       int64     `json:"avg_duration_ms"`
	MaxDurationMS       int64     `json:"max_duration_ms"`
	ConnectRate         float64   `json:"connect_rate"`
	IntentA             int64     `json:"intent_a"`
	IntentB             int64     `json:"intent_b"`
	IntentC             int64     `json:"intent_c"`
	IntentD             int64     `json:"intent_d"`
	IntentE             int64     `json:"intent_e"`
	BoundaryTriggers    int64     `json:"boundary_triggers"`
	BadcasesNew         int64     `json:"badcases_new"`
	BadcasesFixed       int64     `json:"badcases_fixed"`
	SkillsUsed          int64     `json:"skills_used"`
	LLMTokensTotal      int64     `json:"llm_tokens_total"`
	ASRSecondsTotal     int64     `json:"asr_seconds_total"`
	TTSSecondsTotal     int64     `json:"tts_seconds_total"`
	CostTotal           float64   `json:"cost_total"`
	CreatedAt           time.Time `json:"created_at"`
}

// FunnelStat — 表 funnel_stats
type FunnelStat struct {
	StatID      int64     `json:"stat_id"`
	TenantID    string    `json:"tenant_id"`
	StatPeriod  string    `json:"stat_period"`
	StatValue   string    `json:"stat_value"`
	SessionsIn  int64     `json:"sessions_in"`
	IntentA     int64     `json:"intent_a"`
	IntentB     int64     `json:"intent_b"`
	IntentC     int64     `json:"intent_c"`
	IntentD     int64     `json:"intent_d"`
	IntentE     int64     `json:"intent_e"`
	Transferred int64     `json:"transferred"`
	EndedNormal int64     `json:"ended_normal"`
	EndedHangup int64     `json:"ended_hangup"`
	IntentARate float64   `json:"intent_a_rate"`
	IntentBRate float64   `json:"intent_b_rate"`
	IntentCRate float64   `json:"intent_c_rate"`
	SuccessRate float64   `json:"success_rate"`
	CreatedAt   time.Time `json:"created_at"`
}

// BillingRecord — 表 billing_records
type BillingRecord struct {
	BillID      int64     `json:"bill_id"`
	TenantID    string    `json:"tenant_id"`
	SessionID   *string   `json:"session_id,omitempty"`
	CallID      *string   `json:"call_id,omitempty"`
	ServiceType string    `json:"service_type"`
	Provider    *string   `json:"provider,omitempty"`
	Model       *string   `json:"model,omitempty"`
	Amount      float64   `json:"amount"`
	Unit        *string   `json:"unit,omitempty"`
	Quantity    *int64    `json:"quantity,omitempty"`
	UnitPrice   *float64  `json:"unit_price,omitempty"`
	Currency    string    `json:"currency"`
	BillDate    time.Time `json:"bill_date"`
	CreatedAt   time.Time `json:"created_at"`
}

// RateLimit — 表 rate_limits
type RateLimit struct {
	LimitID       int64      `json:"limit_id"`
	TenantID      string     `json:"tenant_id"`
	Scope         string     `json:"scope"`
	MaxValue      int64      `json:"max_value"`
	TimeWindowSec int64      `json:"time_window_sec"`
	CurrentValue  int64      `json:"current_value"`
	ResetAt       *time.Time `json:"reset_at,omitempty"`
	CreatedAt     time.Time  `json:"created_at"`
	UpdatedAt     time.Time  `json:"updated_at"`
}

// =============================================================================
// MODULE 10: 系统/合规/Webhook/审计（5 表）
// =============================================================================

// DNCRecord — 表 dnc_records
type DNCRecord struct {
	Phone     string     `json:"phone"`
	TenantID  string     `json:"tenant_id"`
	Source    string     `json:"source"`
	Reason    *string    `json:"reason,omitempty"`
	AddedBy   *int64     `json:"added_by,omitempty"`
	ExpiresAt *time.Time `json:"expires_at,omitempty"`
	CreatedAt time.Time  `json:"created_at"`
}

// AuditLog — 表 audit_logs
type AuditLog struct {
	AuditID    int64          `json:"audit_id"`
	UserID     *int64         `json:"user_id,omitempty"`
	Username   *string        `json:"username,omitempty"`
	TenantID   *string        `json:"tenant_id,omitempty"`
	Action     string         `json:"action"`
	TargetType *string        `json:"target_type,omitempty"`
	TargetID   *string        `json:"target_id,omitempty"`
	Detail     map[string]any `json:"detail"`
	OldValue   map[string]any `json:"old_value,omitempty"`
	NewValue   map[string]any `json:"new_value,omitempty"`
	IP         *string        `json:"ip,omitempty"`
	UserAgent  *string        `json:"user_agent,omitempty"`
	Result     string         `json:"result"`
	ErrorMsg   *string        `json:"error_msg,omitempty"`
	CreatedAt  time.Time      `json:"created_at"`
}

// Webhook — 表 webhooks
type Webhook struct {
	WebhookID        int64      `json:"webhook_id"`
	TenantID         string     `json:"tenant_id"`
	UserID           *int64     `json:"user_id,omitempty"`
	Name             *string    `json:"name,omitempty"`
	URL              string     `json:"url"`
	Secret           *string    `json:"secret,omitempty"`
	Events           []string   `json:"events"`
	RetryMax         int64      `json:"retry_max"`
	RetryIntervalSec int64      `json:"retry_interval_sec"`
	TimeoutSec       int64      `json:"timeout_sec"`
	Enabled          bool       `json:"enabled"`
	LastFiredAt      *time.Time `json:"last_fired_at,omitempty"`
	LastStatus       *int64     `json:"last_status,omitempty"`
	CreatedAt        time.Time  `json:"created_at"`
	UpdatedAt        time.Time  `json:"updated_at"`
}

// FeatureFlag — 表 feature_flags
type FeatureFlag struct {
	FlagID      int64          `json:"flag_id"`
	Key         string         `json:"key"`
	Name        string         `json:"name"`
	Description *string        `json:"description,omitempty"`
	Scope       string         `json:"scope"`
	Rule        map[string]any `json:"rule"`
	Enabled     bool           `json:"enabled"`
	CreatedAt   time.Time      `json:"created_at"`
	UpdatedAt   time.Time      `json:"updated_at"`
}

// Config — 表 configs
type Config struct {
	ConfigKey   string    `json:"config_key"`
	ConfigValue string    `json:"config_value"`
	Description *string   `json:"description,omitempty"`
	Category    *string   `json:"category,omitempty"`
	Sensitive   bool      `json:"sensitive"`
	UpdatedAt   time.Time `json:"updated_at"`
}

// =============================================================================
// Admin API 返回专用（不直接映射表，但经常用到）
// =============================================================================

// BadcaseSuggestion — Admin API 聚合建议返回
type BadcaseSuggestion struct {
	Category      string   `json:"category"`
	Summary       string   `json:"summary"`
	SampleTexts   []string `json:"sample_texts"`
	Suggestion    string   `json:"suggestion"`
	ApproveAction string   `json:"approve_action"`
}

// BadcaseAggregate — Admin API 聚合视图
type BadcaseAggregate struct {
	BoundaryType string `json:"boundary_type"`
	Action       string `json:"action"`
	Count        int    `json:"count"`
	SampleText   string `json:"sample_text"`
	SampleReason string `json:"sample_reason"`
}

// =============================================================================
// 话术编排（flow-and-routing-requirements.md §9.1）
// =============================================================================

// FlowTemplate — 表 flow_templates，话术模板
type FlowTemplate struct {
	TemplateID  int64          `json:"template_id"`
	TenantID    string         `json:"tenant_id"`
	Name        string         `json:"name"`
	Description string         `json:"description"`
	EntryNode   string         `json:"entry_node"`
	RootID      int64          `json:"root_id"`
	Status      string         `json:"status"`
	Version     int64          `json:"version"`
	GlobalsJSON map[string]any `json:"globals_json"`
	NodeCount   int64          `json:"node_count"`
	CreatedAt   time.Time      `json:"created_at"`
	UpdatedAt   time.Time      `json:"updated_at"`
	DeletedAt   *time.Time     `json:"deleted_at,omitempty"`
	// 仅列表查询时填充（JOIN scenarios 带出），DB 不存。呼入路由选择模板时显示，避免只看 flow-xxx 机器名
	ScenarioName string `json:"scenario_name,omitempty"`
	ScenarioID   string `json:"scenario_id,omitempty"`
}

// FlowNode — 表 flow_nodes，话术节点（三维配置）
type FlowNode struct {
	NodeID         int64          `json:"node_id"`
	TemplateID     int64          `json:"template_id"`
	NodeKey        string         `json:"node_key"`
	NodeSeq        int64          `json:"node_seq"`
	Name           string         `json:"name"`
	Description    string         `json:"description"`
	NodeType       string         `json:"node_type"`
	Scene          string         `json:"scene"`
	Mode           string         `json:"mode"`
	BInterrupt     bool           `json:"b_interrupt"`
	AdjustKeyword  string         `json:"adjust_keyword"`
	MinSpeakMs     int64          `json:"min_speak_ms"`
	MinPauseMs     int64          `json:"min_pause_ms"`
	MaxWaitingMs   int64          `json:"max_waiting_ms"`
	MaxRecordingMs int64          `json:"max_recording_ms"`
	Gain           float64        `json:"gain"`
	Retry          int64          `json:"retry"`
	ActionJSON     map[string]any `json:"action_json"`
	FallbackJSON   map[string]any `json:"fallback_json"`
	// MetaJSON — 节点元数据：fetch[] 取数声明 / deps 变量依赖（AI话术变量改造.md §4.5）
	MetaJSON  map[string]any `json:"meta_json"`
	PositionX int64          `json:"position_x"`
	PositionY int64          `json:"position_y"`
	Disabled  bool           `json:"disabled"`
	CreatedAt time.Time      `json:"created_at"`
	UpdatedAt time.Time      `json:"updated_at"`
}

// FlowNodeContent — 表 flow_node_contents，节点内容段
type FlowNodeContent struct {
	ContentID  int64     `json:"content_id"`
	NodeID     int64     `json:"node_id"`
	Seq        int64     `json:"seq"`
	Ctype      string    `json:"ctype"`
	Text       string    `json:"text"`
	AudioPath  string    `json:"audio_path"`
	SpeechRate float64   `json:"speech_rate"`
	CreatedAt  time.Time `json:"created_at"`
}

// FlowNodeKey — 表 flow_node_keys，关键词路由
type FlowNodeKey struct {
	KeyID     int64     `json:"key_id"`
	NodeID    int64     `json:"node_id"`
	MatchRe   string    `json:"match_re"`
	GotoKey   string    `json:"goto_key"`
	Weight    int64     `json:"weight"`
	CreatedAt time.Time `json:"created_at"`
}

// BizAPIEndpoint — 表 biz_api_endpoints，节点级取数的外部业务接口（AI话术变量改造.md §4.2）
//
// 只存定义，不存运行态。sign_secret_enc 不进 JSON：任何接口都不返回密钥明文。
type BizAPIEndpoint struct {
	EndpointID   int64          `json:"endpoint_id"`
	TenantID     string         `json:"tenant_id"`
	Name         string         `json:"name"`
	BizLine      string         `json:"biz_line"`
	FetchKey     string         `json:"fetch_key"`
	Method       string         `json:"method"`
	URL          string         `json:"url"`
	HeadersJSON  map[string]any `json:"headers_json"`
	Envelope     bool           `json:"envelope"`
	BodyTemplate string         `json:"body_template"`
	SignMode     string         `json:"sign_mode"`
	Adapter      string         `json:"adapter"`
	TimeoutMs    int64          `json:"timeout_ms"`
	Retry        int64          `json:"retry"`
	OnFail       string         `json:"on_fail"`
	VarMapJSON   map[string]any `json:"var_map_json"`
	Enabled      bool           `json:"enabled"`
	CreatedAt    time.Time      `json:"created_at"`
	UpdatedAt    time.Time      `json:"updated_at"`
	HasSecret    bool           `json:"has_secret"` // 仅展示：是否已配签名密钥
}

// NumberGroup — 表 number_groups，号码组（M5）
type NumberGroup struct {
	GroupID     string    `json:"group_id"`
	TenantID    string    `json:"tenant_id"`
	Name        string    `json:"name"`
	Description string    `json:"description"`
	CreatedAt   time.Time `json:"created_at"`
	UpdatedAt   time.Time `json:"updated_at"`
}

// RouteRule — 表 route_rules，呼入路由规则（M3，与 NSBC dialplan rule 关联）
type RouteRule struct {
	RouteID     int64  `json:"route_id"`
	TenantID    string `json:"tenant_id"`
	MatchRe     string `json:"match_re"`
	DetailName  string `json:"detail_name"`
	RouteName   string `json:"route_name"`
	TemplateID  int64  `json:"template_id"`
	BackendName string `json:"backend_name"`
	// ProfileName — NSBC sip_profile：internal(5060) / external(5080)。
	// dialplan 按 profile 分区匹配，所以同一号码可以在两个入口进不同场景。
	ProfileName  string    `json:"profile_name"`
	Priority     int64     `json:"priority"`
	Enabled      bool      `json:"enabled"`
	NsbcTenantID int64     `json:"nsbc_tenant_id"`
	NsbcRuleID   *int64    `json:"nsbc_rule_id,omitempty"`
	SyncStatus   string    `json:"sync_status"`
	LastError    string    `json:"last_error"`
	CreatedAt    time.Time `json:"created_at"`
	UpdatedAt    time.Time `json:"updated_at"`
}
