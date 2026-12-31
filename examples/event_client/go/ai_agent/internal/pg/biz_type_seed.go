// Package pg — 业务类型字典的默认种子数据（v2）
//
// 设计取舍：
//   - 「大类 → 细分」两级不变，营销/通知/催收/回访等语义放到 purpose 维度，不塞进名称
//   - 合规敏感类型（催收/医疗/政务/金融营销/未成年人）落 compliance_level + tags，便于策略引擎按标签管控
//   - 编码即路径（edu / edu.k12）：细分编码先写父级编码，path 直接复用编码，接口/权限判断稳定
//   - 补一档「呼入客服」大类（direction=inbound），解决呼入场景没有业务类型可选的问题
//   - 升级用 seed_state 版本号控制，只补一次，不会把用户删掉的内置类型反复加回来
package pg

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"hash/crc32"
	"log/slog"
	"strings"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// bizSeedKey — seed_state 里的键名
const bizSeedKey = "biz_types"

// bizSeedSub — 业务细分种子
type bizSeedSub struct {
	Name      string
	Code      string   // 全路径编码：edu.k12
	Purpose   string   // 空 = 继承大类
	Marketing *bool    // 空 = 继承大类
	Consent   *bool    // 空 = 继承大类
	Level     string   // 合规等级，空 = 继承大类
	Tags      []string // 追加标签
	Direction string   // inbound / outbound / both，空 = 继承大类
	Window    string   // 外呼时段，空 = 继承大类
}

// bizSeedCat — 业务大类种子
type bizSeedCat struct {
	Name      string
	Code      string
	Purpose   string
	Marketing bool
	Consent   bool
	Level     string // low | medium | high
	Tags      []string
	Channels  []string
	Direction string
	Window    string
	Subs      []bizSeedSub
}

func boolPtr(v bool) *bool { return &v }

// bizSeedCats — 默认业务类型清单（16 个大类）
var bizSeedCats = []bizSeedCat{
	{
		Name: "教育培训", Code: "edu", Purpose: "invite", Marketing: true, Consent: true,
		Level: "medium", Tags: []string{"教育"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "outbound", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "K12 辅导", Code: "edu.k12", Purpose: "invite", Level: "medium", Tags: []string{"未成年人"}},
			{Name: "职业教育", Code: "edu.vocational", Purpose: "invite"},
			{Name: "学前教育", Code: "edu.preschool", Purpose: "invite", Level: "high", Tags: []string{"未成年人"}},
			{Name: "留学语培", Code: "edu.abroad", Purpose: "invite"},
			{Name: "课程续费", Code: "edu.renew", Purpose: "marketing"},
		},
	},
	{
		Name: "金融理财", Code: "finance", Purpose: "marketing", Marketing: true, Consent: true,
		Level: "high", Tags: []string{"金融"}, Channels: []string{"voice", "sms", "human"},
		Direction: "outbound", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "银行贷款", Code: "finance.loan", Purpose: "invite", Level: "high"},
			{Name: "信用卡", Code: "finance.card", Purpose: "marketing", Level: "high"},
			{Name: "证券开户", Code: "finance.securities", Purpose: "marketing", Level: "high"},
			{Name: "保险产品", Code: "finance.insurance", Purpose: "marketing", Level: "high"},
			{Name: "贷后催收", Code: "finance.collection", Purpose: "collection", Marketing: boolPtr(false),
				Consent: boolPtr(false), Level: "high", Tags: []string{"催收"}, Window: "08:00-21:00"},
			{Name: "逾期提醒", Code: "finance.overdue", Purpose: "collection", Marketing: boolPtr(false),
				Consent: boolPtr(false), Level: "high", Tags: []string{"催收"}, Window: "08:00-21:00"},
			{Name: "理财回访", Code: "finance.wealth_callback", Purpose: "callback", Level: "high"},
			{Name: "支付安全", Code: "finance.payment_security", Purpose: "notify",
				Marketing: boolPtr(false), Consent: boolPtr(false), Level: "high", Tags: []string{"反欺诈"}},
			{Name: "反欺诈提醒", Code: "finance.antifraud", Purpose: "notify",
				Marketing: boolPtr(false), Consent: boolPtr(false), Level: "high", Tags: []string{"反欺诈"}},
		},
	},
	{
		Name: "医疗健康", Code: "medical", Purpose: "notify", Marketing: false, Consent: true,
		Level: "high", Tags: []string{"医疗"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "both", Window: "08:00-20:00",
		Subs: []bizSeedSub{
			{Name: "体检预约", Code: "medical.checkup", Purpose: "invite"},
			{Name: "用药回访", Code: "medical.medication", Purpose: "callback"},
			{Name: "健康管理", Code: "medical.health", Purpose: "callback"},
			{Name: "预约提醒", Code: "medical.appointment", Purpose: "notify", Consent: boolPtr(false)},
			{Name: "复诊提醒", Code: "medical.revisit", Purpose: "notify", Consent: boolPtr(false)},
			{Name: "报告解读", Code: "medical.report", Purpose: "callback"},
			{Name: "理赔回访", Code: "medical.claim", Purpose: "callback"},
		},
	},
	{
		Name: "电商零售", Code: "ecommerce", Purpose: "notify", Marketing: false, Consent: false,
		Level: "low", Tags: []string{"零售"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "both", Window: "09:00-21:00",
		Subs: []bizSeedSub{
			{Name: "订单回访", Code: "ecommerce.order", Purpose: "callback"},
			{Name: "售后关怀", Code: "ecommerce.aftersale", Purpose: "callback"},
			{Name: "促销通知", Code: "ecommerce.promo", Purpose: "marketing",
				Marketing: boolPtr(true), Consent: boolPtr(true)},
			{Name: "物流通知", Code: "ecommerce.logistics", Purpose: "notify"},
			{Name: "退款通知", Code: "ecommerce.refund", Purpose: "notify"},
			{Name: "催付提醒", Code: "ecommerce.payment_remind", Purpose: "notify", Consent: boolPtr(false)},
			{Name: "会员营销", Code: "ecommerce.member_marketing", Purpose: "marketing",
				Marketing: boolPtr(true), Consent: boolPtr(true)},
		},
	},
	{
		Name: "汽车服务", Code: "auto", Purpose: "notify", Marketing: false, Consent: false,
		Level: "low", Tags: []string{"汽车"}, Channels: []string{"voice", "sms"},
		Direction: "both", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "保养提醒", Code: "auto.maintenance", Purpose: "notify"},
			{Name: "续保提醒", Code: "auto.renew_insurance", Purpose: "marketing",
				Marketing: boolPtr(true), Consent: boolPtr(true)},
			{Name: "试驾邀约", Code: "auto.testdrive", Purpose: "invite", Marketing: boolPtr(true)},
			{Name: "维修保养", Code: "auto.repair", Purpose: "notify"},
			{Name: "事故理赔", Code: "auto.accident_claim", Purpose: "callback"},
			{Name: "道路救援", Code: "auto.rescue", Purpose: "service", Consent: boolPtr(false), Window: "00:00-24:00"},
			{Name: "车险续保", Code: "auto.car_insurance_renew", Purpose: "marketing",
				Marketing: boolPtr(true), Consent: boolPtr(true)},
		},
	},
	{
		Name: "房产家居", Code: "realestate", Purpose: "notify", Marketing: false, Consent: false,
		Level: "low", Tags: []string{"房产"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "outbound", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "看房邀约", Code: "realestate.viewing", Purpose: "invite", Marketing: boolPtr(true)},
			{Name: "交房通知", Code: "realestate.delivery", Purpose: "notify"},
			{Name: "装修咨询", Code: "realestate.decoration", Purpose: "callback"},
			{Name: "物业通知", Code: "realestate.property_notice", Purpose: "notify"},
			{Name: "租赁回访", Code: "realestate.lease_callback", Purpose: "callback"},
			{Name: "装修回访", Code: "realestate.decoration_callback", Purpose: "callback"},
		},
	},
	{
		Name: "政务民生", Code: "government", Purpose: "notify", Marketing: false, Consent: false,
		Level: "high", Tags: []string{"政务"}, Channels: []string{"voice", "sms"},
		Direction: "both", Window: "09:00-18:00",
		Subs: []bizSeedSub{
			{Name: "满意度调查", Code: "government.survey", Purpose: "survey"},
			{Name: "政策通知", Code: "government.policy", Purpose: "notify"},
			{Name: "预约提醒", Code: "government.appointment", Purpose: "notify"},
			{Name: "社保公积金", Code: "government.social_security", Purpose: "notify"},
			{Name: "税务提醒", Code: "government.tax", Purpose: "notify"},
			{Name: "社区通知", Code: "government.community", Purpose: "notify"},
			{Name: "应急通知", Code: "government.emergency", Purpose: "notify",
				Tags: []string{"应急"}, Window: "00:00-24:00"},
		},
	},
	{
		Name: "其他", Code: "general", Purpose: "callback", Marketing: false, Consent: false,
		Level: "low", Tags: []string{}, Channels: []string{"voice"},
		Direction: "both", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "通用回访", Code: "general.callback", Purpose: "callback"},
		},
	},
	{
		Name: "通信运营商", Code: "telecom", Purpose: "marketing", Marketing: true, Consent: true,
		Level: "medium", Tags: []string{"通信"}, Channels: []string{"voice", "sms"},
		Direction: "both", Window: "09:00-20:00",
		Subs: []bizSeedSub{
			{Name: "套餐升级", Code: "telecom.plan_upgrade", Purpose: "marketing"},
			{Name: "宽带办理", Code: "telecom.broadband", Purpose: "marketing"},
			{Name: "欠费提醒", Code: "telecom.arrears", Purpose: "collection",
				Marketing: boolPtr(false), Tags: []string{"欠费"}},
			{Name: "携号转网", Code: "telecom.number_port", Purpose: "marketing"},
			{Name: "满意度回访", Code: "telecom.satisfaction", Purpose: "survey", Marketing: boolPtr(false)},
		},
	},
	{
		Name: "物流快递", Code: "logistics", Purpose: "notify", Marketing: false, Consent: false,
		Level: "low", Tags: []string{"物流"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "both", Window: "08:00-21:00",
		Subs: []bizSeedSub{
			{Name: "派件通知", Code: "logistics.delivery", Purpose: "notify"},
			{Name: "取件提醒", Code: "logistics.pickup", Purpose: "notify"},
			{Name: "异常件", Code: "logistics.exception", Purpose: "notify"},
			{Name: "理赔回访", Code: "logistics.claim", Purpose: "callback"},
		},
	},
	{
		Name: "生活服务", Code: "lifestyle", Purpose: "invite", Marketing: true, Consent: true,
		Level: "low", Tags: []string{"生活服务"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "outbound", Window: "09:00-21:00",
		Subs: []bizSeedSub{
			{Name: "餐饮预订", Code: "lifestyle.restaurant", Purpose: "invite", Marketing: boolPtr(false)},
			{Name: "酒店旅游", Code: "lifestyle.travel", Purpose: "invite"},
			{Name: "家政服务", Code: "lifestyle.housekeeping", Purpose: "invite", Marketing: boolPtr(false)},
			{Name: "到店邀约", Code: "lifestyle.store_invite", Purpose: "invite"},
		},
	},
	{
		Name: "互联网/平台服务", Code: "internet", Purpose: "marketing", Marketing: true, Consent: true,
		Level: "medium", Tags: []string{"互联网"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "both", Window: "09:00-21:00",
		Subs: []bizSeedSub{
			{Name: "会员续费", Code: "internet.member_renew", Purpose: "marketing"},
			{Name: "活动邀约", Code: "internet.campaign", Purpose: "marketing"},
			{Name: "账号安全", Code: "internet.account_security", Purpose: "notify",
				Marketing: boolPtr(false), Consent: boolPtr(false), Level: "high", Tags: []string{"账号安全"}},
			{Name: "用户回访", Code: "internet.user_callback", Purpose: "callback", Marketing: boolPtr(false)},
		},
	},
	{
		Name: "企业服务/招聘人力", Code: "enterprise", Purpose: "invite", Marketing: true, Consent: true,
		Level: "low", Tags: []string{"企业服务"}, Channels: []string{"voice", "sms"},
		Direction: "outbound", Window: "09:00-19:00",
		Subs: []bizSeedSub{
			{Name: "面试邀约", Code: "enterprise.interview", Purpose: "invite"},
			{Name: "入职提醒", Code: "enterprise.onboarding", Purpose: "notify", Consent: boolPtr(false)},
			{Name: "客户续费", Code: "enterprise.renewal", Purpose: "marketing"},
			{Name: "企业回访", Code: "enterprise.callback", Purpose: "callback", Marketing: boolPtr(false)},
		},
	},
	{
		Name: "物业/社区", Code: "property", Purpose: "notify", Marketing: false, Consent: false,
		Level: "low", Tags: []string{"物业"}, Channels: []string{"voice", "sms", "wechat"},
		Direction: "both", Window: "08:00-20:00",
		Subs: []bizSeedSub{
			{Name: "物业通知", Code: "property.notice", Purpose: "notify"},
			{Name: "缴费提醒", Code: "property.payment", Purpose: "notify", Consent: boolPtr(false)},
			{Name: "社区活动", Code: "property.activity", Purpose: "invite", Marketing: boolPtr(false)},
			{Name: "报修回访", Code: "property.repair", Purpose: "callback"},
		},
	},
	{
		Name: "公益/应急通知", Code: "public_welfare", Purpose: "notify", Marketing: false, Consent: true,
		Level: "high", Tags: []string{"公益"}, Channels: []string{"voice", "sms"},
		Direction: "both", Window: "08:00-21:00",
		Subs: []bizSeedSub{
			{Name: "公益募捐", Code: "public_welfare.donation", Purpose: "invite"},
			{Name: "灾害预警", Code: "public_welfare.disaster", Purpose: "notify",
				Consent: boolPtr(false), Tags: []string{"应急"}, Window: "00:00-24:00"},
			{Name: "应急通知", Code: "public_welfare.emergency", Purpose: "notify",
				Consent: boolPtr(false), Tags: []string{"应急"}, Window: "00:00-24:00"},
			{Name: "安全提醒", Code: "public_welfare.safety", Purpose: "notify",
				Consent: boolPtr(false), Level: "medium"},
		},
	},
	{
		Name: "呼入客服", Code: "inbound_service", Purpose: "service", Marketing: false, Consent: false,
		Level: "medium", Tags: []string{"呼入"}, Channels: []string{"voice", "human"},
		Direction: "inbound", Window: "00:00-24:00",
		Subs: []bizSeedSub{
			{Name: "咨询应答", Code: "inbound.consult", Purpose: "service"},
			{Name: "投诉受理", Code: "inbound.complaint", Purpose: "service", Tags: []string{"投诉"}},
			{Name: "故障报修", Code: "inbound.repair", Purpose: "service"},
			{Name: "订单查询", Code: "inbound.order_query", Purpose: "service"},
			{Name: "退订受理", Code: "inbound.optout", Purpose: "service", Tags: []string{"退订"}},
		},
	},
}

// bizSeedRow — 拍平后的种子行（大类 + 细分统一处理）
type bizSeedRow struct {
	ID        string
	ParentID  *string
	Name      string
	Code      string
	Path      string
	Level     int
	Direction string
	Purpose   string
	Marketing bool
	Consent   bool
	Compliance string
	Tags      []string
	Channels  []string
	Window    string
	SortOrder int
}

// bizSeedID — 确定性主键（同租户重复播种命中同一 id）
func bizSeedID(tenantID, code string) string {
	sum := crc32.ChecksumIEEE([]byte(tenantID))
	return fmt.Sprintf("bt_%08x_%s", sum, strings.ReplaceAll(code, ".", "_"))
}

// catSeedRow 大类种子行
func catSeedRow(tenantID string, i int, cat bizSeedCat) bizSeedRow {
	return bizSeedRow{
		ID: bizSeedID(tenantID, cat.Code), ParentID: nil, Name: cat.Name, Code: cat.Code,
		Path: cat.Code, Level: 1,
		Direction: cat.Direction, Purpose: cat.Purpose, Marketing: cat.Marketing, Consent: cat.Consent,
		Compliance: cat.Level, Tags: cat.Tags, Channels: cat.Channels, Window: cat.Window,
		SortOrder: (i + 1) * 10,
	}
}

// subSeedRows 细分种子行；parentID 必须是库里真实的大类主键
// （老租户的大类主键是 v1 的序号式 id，不能用确定性 id，否则外键会失败）
func subSeedRows(tenantID, parentID string, i int, cat bizSeedCat) []bizSeedRow {
	rows := make([]bizSeedRow, 0, len(cat.Subs))
	for j, sub := range cat.Subs {
		row := bizSeedRow{
			ID: bizSeedID(tenantID, sub.Code), ParentID: &parentID, Name: sub.Name, Code: sub.Code,
			Path: sub.Code, Level: 2, Direction: cat.Direction, Purpose: cat.Purpose,
			Marketing: cat.Marketing, Consent: cat.Consent, Compliance: cat.Level,
			Tags: cat.Tags, Channels: cat.Channels, Window: cat.Window, SortOrder: (i+1)*10 + j + 1,
		}
		if sub.Purpose != "" {
			row.Purpose = sub.Purpose
		}
		if sub.Marketing != nil {
			row.Marketing = *sub.Marketing
		}
		if sub.Consent != nil {
			row.Consent = *sub.Consent
		}
		if sub.Level != "" {
			row.Compliance = sub.Level
		}
		if len(sub.Tags) > 0 {
			row.Tags = sub.Tags
		}
		if sub.Direction != "" {
			row.Direction = sub.Direction
		}
		if sub.Window != "" {
			row.Window = sub.Window
		}
		rows = append(rows, row)
	}
	return rows
}

// SeedBizTypes — 播种 / 增量补齐默认业务类型。
//  1. 字典为空的租户：全量播种（新租户开箱即用）
//  2. 版本落后（seed_state < BizTypeSeedVersion）：为已有字典的租户补齐新增大类/细分，
//     并把治理维度回填到内置行上（只跑一次，尊重用户已停用的状态）
func SeedBizTypes(ctx context.Context, pool *pgxpool.Pool) error {
	tenants, err := pool.Query(ctx, `
		SELECT t.tenant_id FROM tenants t
		WHERE NOT EXISTS (SELECT 1 FROM biz_types b WHERE b.tenant_id = t.tenant_id)`)
	if err != nil {
		return fmt.Errorf("list tenants for biz_types seed: %w", err)
	}
	emptyTenants := make([]string, 0, 8)
	for tenants.Next() {
		var id string
		if err := tenants.Scan(&id); err == nil && id != "" {
			emptyTenants = append(emptyTenants, id)
		}
	}
	tenants.Close()

	for _, tid := range emptyTenants {
		if err := seedTenantBizTypes(ctx, pool, tid); err != nil {
			return err
		}
		slog.Info("biz_types seeded", "tenant", tid, "categories", len(bizSeedCats))
	}

	ver, err := SeedVersion(ctx, pool, bizSeedKey)
	if err != nil {
		return err
	}
	if ver >= BizTypeSeedVersion {
		return nil
	}

	all, err := pool.Query(ctx, `SELECT tenant_id FROM tenants`)
	if err != nil {
		return fmt.Errorf("list tenants for biz_types upgrade: %w", err)
	}
	allTenants := make([]string, 0, 8)
	for all.Next() {
		var id string
		if err := all.Scan(&id); err == nil && id != "" {
			allTenants = append(allTenants, id)
		}
	}
	all.Close()

	added := 0
	for _, tid := range allTenants {
		n, err := upgradeTenantBizTypes(ctx, pool, tid)
		if err != nil {
			return err
		}
		added += n
		slog.Info("biz_types upgraded", "tenant", tid, "version", BizTypeSeedVersion, "added", n)
	}
	return SetSeedVersion(ctx, pool, bizSeedKey, BizTypeSeedVersion)
}

// seedTenantBizTypes 全量播种（空字典租户）：先大类，再用真实大类主键挂细分
func seedTenantBizTypes(ctx context.Context, pool *pgxpool.Pool, tenantID string) error {
	for i, cat := range bizSeedCats {
		catRow := catSeedRow(tenantID, i, cat)
		if err := insertBizSeedRow(ctx, pool, tenantID, catRow); err != nil {
			return err
		}
		for _, row := range subSeedRows(tenantID, catRow.ID, i, cat) {
			if err := insertBizSeedRow(ctx, pool, tenantID, row); err != nil {
				return err
			}
		}
	}
	return nil
}

// upgradeTenantBizTypes 增量补齐：按编码优先、名称兜底匹配内置行；缺失的插入。
// 返回新增行数（仅统计新插入的，回填老行不算）。
func upgradeTenantBizTypes(ctx context.Context, pool *pgxpool.Pool, tenantID string) (int, error) {
	added := 0
	for i, cat := range bizSeedCats {
		catID, catAdded, err := ensureBizSeedRow(ctx, pool, tenantID, catSeedRow(tenantID, i, cat))
		if err != nil {
			return added, err
		}
		if catAdded {
			added++
		}
		for _, row := range subSeedRows(tenantID, catID, i, cat) {
			_, subAdded, err := ensureBizSeedRow(ctx, pool, tenantID, row)
			if err != nil {
				return added, err
			}
			if subAdded {
				added++
			}
		}
	}
	return added, nil
}

// ensureBizSeedRow 匹配到就回填治理维度（名称/启用状态不动），匹配不到就插入。
// 返回真实主键与「是否新插入」。
func ensureBizSeedRow(ctx context.Context, pool *pgxpool.Pool, tenantID string, row bizSeedRow) (string, bool, error) {
	existingID, err := findBizSeedRow(ctx, pool, tenantID, row)
	if err == nil {
		// 老行（v1 只有大类有编码）：回填编码/路径/治理维度，名称与启用状态保持不动
		if _, uerr := pool.Exec(ctx, `
			UPDATE biz_types SET code = $3, path = $4, direction = $5, purpose = $6,
				is_marketing = $7, need_consent = $8, compliance_level = $9,
				tags = $10::jsonb, channels = $11::jsonb, call_window = $12,
				scope = 'system', updated_at = NOW()
			WHERE tenant_id = $1 AND biz_id = $2`,
			tenantID, existingID, row.Code, row.Path, row.Direction, row.Purpose,
			row.Marketing, row.Consent, row.Compliance,
			mustJSON(row.Tags), mustJSON(row.Channels), row.Window); uerr != nil {
			return existingID, false, fmt.Errorf("upgrade biz type %s: %w", row.Name, uerr)
		}
		return existingID, false, nil
	}
	if !errors.Is(err, pgx.ErrNoRows) {
		return "", false, fmt.Errorf("match biz type %s: %w", row.Name, err)
	}

	if err := insertBizSeedRow(ctx, pool, tenantID, row); err != nil {
		return "", false, err
	}
	// 插入可能命中 ON CONFLICT（确定性主键已存在），以库里真实行为准
	id, err := findBizSeedRow(ctx, pool, tenantID, row)
	if err != nil {
		return "", false, fmt.Errorf("reload biz type %s: %w", row.Name, err)
	}
	return id, true, nil
}

// findBizSeedRow 按编码 → 名称（同父级）查找内置行主键
func findBizSeedRow(ctx context.Context, pool *pgxpool.Pool, tenantID string, row bizSeedRow) (string, error) {
	var id string
	if row.Code != "" {
		err := pool.QueryRow(ctx,
			`SELECT biz_id FROM biz_types WHERE tenant_id = $1 AND code = $2 LIMIT 1`,
			tenantID, row.Code).Scan(&id)
		if err == nil {
			return id, nil
		}
		if !errors.Is(err, pgx.ErrNoRows) {
			return "", err
		}
	}
	if row.ParentID == nil {
		return id, pool.QueryRow(ctx,
			`SELECT biz_id FROM biz_types WHERE tenant_id = $1 AND name = $2 AND parent_id IS NULL LIMIT 1`,
			tenantID, row.Name).Scan(&id)
	}
	return id, pool.QueryRow(ctx,
		`SELECT biz_id FROM biz_types WHERE tenant_id = $1 AND name = $2 AND parent_id = $3 LIMIT 1`,
		tenantID, row.Name, *row.ParentID).Scan(&id)
}

// insertBizSeedRow 插入内置行（系统预置 scope=system）
func insertBizSeedRow(ctx context.Context, pool *pgxpool.Pool, tenantID string, row bizSeedRow) error {
	_, err := pool.Exec(ctx, `
		INSERT INTO biz_types (biz_id, tenant_id, name, parent_id, level, code, path, direction,
			purpose, is_marketing, need_consent, compliance_level, tags, channels,
			call_window, sort_order, enabled, scope)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13::jsonb,$14::jsonb,$15,$16,TRUE,'system')
		ON CONFLICT (biz_id) DO NOTHING`,
		row.ID, tenantID, row.Name, row.ParentID, row.Level, row.Code, row.Path, row.Direction,
		row.Purpose, row.Marketing, row.Consent, row.Compliance,
		mustJSON(row.Tags), mustJSON(row.Channels), row.Window, row.SortOrder)
	if err != nil {
		return fmt.Errorf("insert biz type %s: %w", row.Name, err)
	}
	return nil
}

func mustJSON(v []string) string {
	if len(v) == 0 {
		return "[]"
	}
	b, err := json.Marshal(v)
	if err != nil {
		return "[]"
	}
	return string(b)
}
