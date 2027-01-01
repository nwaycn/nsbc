#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tls_io.h"

#ifdef NSBC_WITH_OPENSSL
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "tls_io.h"
#include "log.h"                 /* 安全修复 P0-6：统一 llog 宏，禁止 fprintf(stderr) */
#include "openssl_compat.h"   /* 版本兼容层（自动 include err.h/ssl.h/evp.h）*/

/* 安全修复 P0-6：统一的 OpenSSL 错误栈日志 helper。
 * 原来代码用 ERR_print_errors_fp(stderr) — 绕过 llog 体系直接写 stderr，
 * 生产环境 stderr 被收集到日志系统 = 密钥路径泄漏 + 日志量爆炸。
 * 现在用 ERR_error_string_n 取到本地 buffer 再 llog。 */
static void tls_log_openssl_err(const char *where)
{
    unsigned long e = ERR_get_error();
    if (e == 0) return;
    char buf[256];
    ERR_error_string_n(e, buf, sizeof(buf));
    llog(LOG_ERR, "tls", "openssl err at %s: code=%lu %s", where, e, buf);
}

struct tls_ctx {
    SSL_CTX *ssl;
};

/* 保护所有 tls_ctx->ssl 槽位的读取（SSL_new）与释放（SSL_CTX_free + 置 NULL）。
 * 注意 tls_ctx 外层壳不随热重载 free（见 tls_ctx_free 注释），因此全局锁足够消除 UAF。 */
static pthread_mutex_t g_tls_ctx_mu = PTHREAD_MUTEX_INITIALIZER;

struct tls_conn {
    SSL *ssl;
    int fd;
};

tls_ctx_t *tls_ctx_server_new(const tls_cfg_t *cfg)
{
    FILE *cert_fp = NULL, *key_fp = NULL;
    tls_ctx_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;

    /* ---------- 前置检查：文件可读 + errno ---------- */
    /* 安全修复 P0-6：入口 cfg 信息打 DEBUG，**私钥路径必须 REDACTED**。
     * 之前用 fprintf(stderr) 直接输出 key_pem 完整路径——任何 stderr 被
     * 收集到日志系统 = 密钥路径泄漏。 */
    {
        const char *cert = cfg->cert_pem ? cfg->cert_pem : "(null)";
        llog(LOG_DEBUG, "tls", "cfg: cert=%s key=<REDACTED> min_tls=%d",
             cert, cfg->min_tls12 ? 12 : 13);
    }
    if (!cfg->cert_pem || !cfg->cert_pem[0]) {
        llog(LOG_ERR, "tls", "cert_pem is empty");
        goto fail;
    }
    cert_fp = fopen(cfg->cert_pem, "rb");
    if (!cert_fp) {
        llog(LOG_ERR, "tls", "failed to read certificate: %s (errno=%d: %s)",
             cfg->cert_pem, errno, strerror(errno));
        goto fail;
    }
    fclose(cert_fp); cert_fp = NULL;

    if (!cfg->key_pem || !cfg->key_pem[0]) {
        llog(LOG_ERR, "tls", "key_pem is empty");
        goto fail;
    }
    key_fp = fopen(cfg->key_pem, "rb");
    if (!key_fp) {
        /* 注意：不打印 cfg->key_pem 完整路径，只打 errno——路径已知是私钥文件 */
        llog(LOG_ERR, "tls", "failed to read private key: errno=%d (%s)",
             errno, strerror(errno));
        goto fail;
    }
    fclose(key_fp); key_fp = NULL;

    /* ---------- OpenSSL 全局初始化（1.0.x 必须；1.1+ 幂等安全）---------- */
    nsbc_openssl_init();

    /* ---------- OpenSSL TLS 上下文 ---------- */
    c->ssl = SSL_CTX_new(TLS_server_method());
    if (!c->ssl) {
        llog(LOG_ERR, "tls", "SSL_CTX_new failed");
        tls_log_openssl_err("SSL_CTX_new");
        goto fail;
    }
    /* 优先 TLS 1.3（RFC 8446），按 REQ-SIP-TCP-003 允许 1.2 回退 */
    SSL_CTX_set_min_proto_version(c->ssl,
        cfg->min_tls12 ? TLS1_2_VERSION : TLS1_3_VERSION);

    /* ---------- Cipher Suite：现代浏览器兼容 ----------
     * 优先级：ECDHE-GCM (PFS+AEAD) > ECDHE-CHACHA20 > RSA-GCM > ECDHE-CBC > RSA-CBC
     * 排除所有 EXPORT/LOW/aNULL/eNULL/MD5/3DES 等不安全套件
     * OpenSSL 1.0.2 默认 cipher list 不包含 ECDHE-GCM 优先级靠前，必须显式设
     * FIPS 模式（CentOS 7 默认）会自动剔除 CHACHA20，不影响 GCM 优先
     */
    SSL_CTX_set_cipher_list(c->ssl,
        "ECDHE-ECDSA-AES128-GCM-SHA256:"
        "ECDHE-RSA-AES128-GCM-SHA256:"
        "ECDHE-ECDSA-AES256-GCM-SHA384:"
        "ECDHE-RSA-AES256-GCM-SHA384:"
        "ECDHE-ECDSA-CHACHA20-POLY1305:"
        "ECDHE-RSA-CHACHA20-POLY1305:"
        "ECDHE-ECDSA-AES128-SHA:"
        "ECDHE-RSA-AES128-SHA:"
        "ECDHE-ECDSA-AES256-SHA:"
        "ECDHE-RSA-AES256-SHA");

    /* ---------- Forward Secrecy：自动选 ECDHE 曲线 ---------- */
    SSL_CTX_set_ecdh_auto(c->ssl, 1);   /* 1.0.2 原生支持 */

    /* ---------- 安全选项 ----------
     * SSL_OP_NO_COMPRESSION：防 CRIME 攻击
     * SSL_OP_SINGLE_DH_USE：每次 DH 握手重新生成临时密钥
     */
    SSL_CTX_set_options(c->ssl, SSL_OP_NO_COMPRESSION | SSL_OP_SINGLE_DH_USE);

    if (SSL_CTX_use_certificate_chain_file(c->ssl, cfg->cert_pem) != 1) {
        llog(LOG_ERR, "tls", "SSL_CTX_use_certificate_chain_file failed (cert=%s)",
             cfg->cert_pem ? cfg->cert_pem : "(null)");
        tls_log_openssl_err("SSL_CTX_use_certificate_chain_file");
        goto fail_ssl;
    }
    if (SSL_CTX_use_PrivateKey_file(c->ssl, cfg->key_pem,
                                    SSL_FILETYPE_PEM) != 1) {
        /* 安全：不打印 cfg->key_pem 完整路径——这是私钥文件 */
        llog(LOG_ERR, "tls", "SSL_CTX_use_PrivateKey_file failed");
        tls_log_openssl_err("SSL_CTX_use_PrivateKey_file");
        goto fail_ssl;
    }
    /* 证书-私钥配对校验：防止证书/私钥来自不同对 */
    if (!SSL_CTX_check_private_key(c->ssl)) {
        llog(LOG_ERR, "tls", "certificate does not match private key");
        tls_log_openssl_err("SSL_CTX_check_private_key");
        goto fail_ssl;
    }

    if (cfg->ca_pem) {
        if (SSL_CTX_load_verify_locations(c->ssl, cfg->ca_pem, NULL) != 1) {
            llog(LOG_ERR, "tls", "SSL_CTX_load_verify_locations failed (ca=%s)", cfg->ca_pem);
            tls_log_openssl_err("SSL_CTX_load_verify_locations");
            goto fail_ssl;
        }
        SSL_CTX_set_verify(c->ssl,
            cfg->require_client_cert
                ? (SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT)
                : SSL_VERIFY_PEER,
            NULL);
    }
    /* 安全修复 P0-6：OK 日志打 DEBUG，**私钥路径 REDACTED**。 */
    llog(LOG_DEBUG, "tls", "ctx ready: cert=%s key=<REDACTED> min_tls=%d",
         cfg->cert_pem ? cfg->cert_pem : "(null)",
         cfg->min_tls12 ? 12 : 13);
    return c;
fail_ssl:
    SSL_CTX_free(c->ssl);
fail:
    if (cert_fp) fclose(cert_fp);
    if (key_fp)  fclose(key_fp);
    free(c);
    return NULL;
}

void *tls_ctx_get_ssl(tls_ctx_t *ctx)
{
    void *p;
    if (!ctx) return NULL;
    pthread_mutex_lock(&g_tls_ctx_mu);
    p = (void *)ctx->ssl;
    pthread_mutex_unlock(&g_tls_ctx_mu);
    return p;
}

void tls_ctx_free(tls_ctx_t *ctx)
{
    SSL_CTX *old;
    if (!ctx)
        return;
    pthread_mutex_lock(&g_tls_ctx_mu);
    old = ctx->ssl;
    ctx->ssl = NULL;
    pthread_mutex_unlock(&g_tls_ctx_mu);
    /* 老连接持有的 SSL* 内部已引用 SSL_CTX，SSL_CTX_free 仅减我们这份引用 */
    if (old)
        SSL_CTX_free(old);
    /* 故意不 free(ctx)：并发线程可能已从 t->cfg.tls_ctx / g_ws.tls_ctx 原子读出壳指针，
     * 壳保留（仅 sizeof(SSL_CTX*) 字节）使其进入锁后看到 ctx->ssl==NULL 安全返回，杜绝 UAF。 */
}

void *tls_ssl_new(tls_ctx_t *ctx)
{
    SSL *ssl = NULL;
    if (!ctx)
        return NULL;
    pthread_mutex_lock(&g_tls_ctx_mu);
    if (ctx->ssl)
        ssl = SSL_new(ctx->ssl);   /* SSL_new 内部 up_ref SSL_CTX */
    pthread_mutex_unlock(&g_tls_ctx_mu);
    return (void *)ssl;
}

tls_conn_t *tls_conn_accept(tls_ctx_t *ctx, int fd)
{
    tls_conn_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    pthread_mutex_lock(&g_tls_ctx_mu);
    if (ctx && ctx->ssl)
        c->ssl = SSL_new(ctx->ssl);   /* 锁内 SSL_new：ctx->ssl 不会被并发 tls_ctx_free 释放 */
    pthread_mutex_unlock(&g_tls_ctx_mu);
    if (!c->ssl) {
        free(c);
        return NULL;
    }
    c->fd = fd;
    SSL_set_fd(c->ssl, fd);
    return c;
}

tls_hs_state_t tls_handshake_step(tls_conn_t *c)
{
    int r = SSL_accept(c->ssl);
    if (r == 1)
        return TLS_HS_OK;
    int e = SSL_get_error(c->ssl, r);
    if (e == SSL_ERROR_WANT_READ)
        return TLS_HS_WANT_READ;
    if (e == SSL_ERROR_WANT_WRITE)
        return TLS_HS_WANT_WRITE;
    return TLS_HS_FAIL;
}

void tls_conn_free(tls_conn_t *c)
{
    if (!c)
        return;
    SSL_shutdown(c->ssl);
    SSL_free(c->ssl);
    free(c);
}

int tls_conn_fd(const tls_conn_t *c) { return c->fd; }

int tls_read(tls_conn_t *c, void *buf, size_t len, int *want_out)
{
    int r = SSL_read(c->ssl, buf, (int)len);
    if (r > 0)
        return r;
    int e = SSL_get_error(c->ssl, r);
    if (e == SSL_ERROR_WANT_READ) {
        if (want_out) *want_out = TLS_WANT_READ;
        return NSBC_AGAIN;
    }
    if (e == SSL_ERROR_WANT_WRITE) {
        if (want_out) *want_out = TLS_WANT_WRITE;
        return NSBC_AGAIN;
    }
    if (e == SSL_ERROR_ZERO_RETURN)
        return NSBC_EOF;
    return NSBC_ERR;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len, int *want_out)
{
    int r = SSL_write(c->ssl, buf, (int)len);
    if (r > 0)
        return r;
    int e = SSL_get_error(c->ssl, r);
    if (e == SSL_ERROR_WANT_WRITE) {
        if (want_out) *want_out = TLS_WANT_WRITE;
        return NSBC_AGAIN;
    }
    if (e == SSL_ERROR_WANT_READ) {
        if (want_out) *want_out = TLS_WANT_READ;
        return NSBC_AGAIN;
    }
    return NSBC_ERR;
}

#else /* ---------- 未启用 OpenSSL：显式 NOTSUP，不伪造 TLS ---------- */

struct tls_ctx { int dummy; };
struct tls_conn { int dummy; };

tls_ctx_t *tls_ctx_server_new(const tls_cfg_t *cfg)
{
    (void)cfg;
    return NULL;
}
void tls_ctx_free(tls_ctx_t *ctx) { (void)ctx; }
void *tls_ctx_get_ssl(tls_ctx_t *ctx) { (void)ctx; return NULL; }
void *tls_ssl_new(tls_ctx_t *ctx) { (void)ctx; return NULL; }
tls_conn_t *tls_conn_accept(tls_ctx_t *ctx, int fd)
{
    (void)ctx;
    (void)fd;
    return NULL;
}
tls_hs_state_t tls_handshake_step(tls_conn_t *c)
{
    (void)c;
    return TLS_HS_FAIL;
}
void tls_conn_free(tls_conn_t *c) { (void)c; }
int tls_conn_fd(const tls_conn_t *c)
{
    (void)c;
    return -1;
}
int tls_read(tls_conn_t *c, void *b, size_t l, int *w)
{
    (void)c; (void)b; (void)l; (void)w;
    return NSBC_NOTSUP;
}
int tls_write(tls_conn_t *c, const void *b, size_t l, int *w)
{
    (void)c; (void)b; (void)l; (void)w;
    return NSBC_NOTSUP;
}
#endif

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
