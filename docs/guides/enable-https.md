# 指南：为服务启用 HTTPS 与本地自签证书

为 [`Server`](../api/net.md#server) 配置 TLS 1.2/1.3 证书并验证加密连接（同时对齐 [Session](../learn/05-session-and-observability.md#sharded-session-and-cookie) Cookie 的 `Secure` 标志）。

## 前置知识

- [Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)
- [Server 生命周期与启动前冻结](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)

## 步骤 1：生成本地自签证书

运行仓库自带脚本生成带 SAN（`localhost`、`127.0.0.1`）的 ECDSA P-256 证书，默认输出到 `.dev-certs/`：

```bash
./scripts/gen-dev-cert.sh
```

脚本会生成 `.dev-certs/cert.pem` 与 `.dev-certs/key.pem`。

## 步骤 2：填充 [`TlsConfig`](../api/transport.md#tlsconfig) 并挂入 [`ServerConfig`](../api/net.md#serverconfig)

按需设置 `certChainFile`、`privateKeyFile` 以及最高协议版本 [`TlsVersion`](../api/transport.md#tlsversion)。若同时使用 [Session](../learn/05-session-and-observability.md#sharded-session-and-cookie)，将 [`CookieConfig`](../api/session.md#cookieconfig) 的 `secure` 置为 `true`。

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

#include <string>

void configureHttps(httpserver::ServerConfig& serverCfg,
                    const std::string& certFile,
                    const std::string& keyFile) {
```

</details>

```cpp
    httpserver::TlsConfig tlsCfg;
    tlsCfg.certChainFile = certFile;
    tlsCfg.privateKeyFile = keyFile;
    tlsCfg.maxProtocolVersion = httpserver::TlsVersion::kTls1_3;

    serverCfg.tls = std::move(tlsCfg);
}
```

## 步骤 3：若使用 CLI，传入证书选项

使用 `httpserver_demo` 时通过 [`--tls-cert`](../api/cli.md#--tls-cert)、[`--tls-key`](../api/cli.md#--tls-key) 与 [`--tls-max-version`](../api/cli.md#--tls-max-version) 启用 HTTPS：

```bash
./scripts/dev-container.sh ./build/release/examples/httpserver_demo \
  --host=127.0.0.1 \
  --port=8443 \
  --io-threads=2 \
  --tls-cert=.dev-certs/cert.pem \
  --tls-key=.dev-certs/key.pem \
  --tls-max-version=1.3
```

用 `curl` 验证握手与响应：

```bash
curl -i --cacert .dev-certs/cert.pem https://127.0.0.1:8443/ping
```

## 完整示例

```cpp
#include "httpserver/net/server.h"

#include <iostream>

int main() {
    httpserver::TlsConfig tlsCfg;
    tlsCfg.certChainFile = ".dev-certs/cert.pem";
    tlsCfg.privateKeyFile = ".dev-certs/key.pem";
    tlsCfg.maxProtocolVersion = httpserver::TlsVersion::kTls1_3;

    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 8443;
    cfg.ioThreads = 2;
    cfg.tls = std::move(tlsCfg);

    httpserver::Server server(cfg);
    if (!server.Get("/ping", [](httpserver::RequestContext& ctx) {
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", "text/plain; charset=utf-8");
            ctx.response.setBody("pong");
        })) {
        return 1;
    }

    if (!server.start()) {
        std::cerr << "Failed to start HTTPS server\n";
        return 1;
    }

    std::cout << "HTTPS listening on port " << server.boundPort() << '\n';
    server.wait();
    return 0;
}
```
