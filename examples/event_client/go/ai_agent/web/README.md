# NSBC AI 客服 · 运营工作台（前端）

外呼/客服运营台的 React 前端。构建产物由 Go 侧 `internal/admin` 通过 `//go:embed` 打进二进制，随 `agent` 一起发布，不需要独立部署静态站点。

## 技术栈

| 层 | 选型 |
|---|---|
| 构建 | Vite 8 + TypeScript |
| UI | React 19 + Ant Design 5（锁定 5.x：6.x 有破坏性变更） |
| 路由 | react-router-dom 7（BrowserRouter，history 模式） |
| 图标 | @ant-design/icons 5 |
| 时间 | dayjs（antd 内建依赖） |

## 开发

```bash
npm install
npm run dev        # http://127.0.0.1:5173，/admin 与 /health 代理到 127.0.0.1:8080
```

后端需先在 `examples/event_client/go` 下启动 agent（默认 8080）。

## 构建（发布）

```bash
npm run build
```

产物直接输出到 `../internal/admin/crud-ui/`（`vite.config.ts` 里的 `build.outDir`），随后：

```bash
cd ../../.. && go build ./ai_agent/...
```

新二进制即可直接访问 `http://127.0.0.1:8080/`。**该目录的产物需要入库**——`go:embed` 在编译期读取，目录为空会导致 `go build` 失败。

## 目录结构

```
src/
  main.tsx            入口
  App.tsx             ConfigProvider(zhCN) + 路由表 + 登录守卫
  index.css           全局基础样式
  lib/api.ts          fetch 封装：Bearer、401 跳登录、分页查询串
  lib/auth.tsx        登录态 Context（token/tenant 持久化、会话恢复）
  lib/types.ts        后端返回结构（PageResult / CampaignTask 等）
  layout/AppLayout.tsx 侧栏分组导航 + 顶栏（租户切换、用户菜单）
  pages/              14 个业务页面，一页一文件
```

## 约定

- 所有请求走 `lib/api.ts` 的 `api.get/post/put/del`，不要裸 `fetch`；错误统一 `App.useApp()` 的 `message` 提示，禁用 antd 静态 `message`。
- 租户 ID 统一用 `useTenantId()`，不要各自读 localStorage。
- 接口面与 Go 侧 `internal/admin/*.go` 一一对应，改接口时同步改这里。
- 列表分页一律走服务端 `page/page_size`；后端暂未支持 `status/keyword` 过滤的页面，筛选只作用于当前页（UI 已注明）。
