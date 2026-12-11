# 安全策略

## 报告漏洞

请**不要**在公开的 Issue 里写安全问题。

到本仓库的 **Security → Report a vulnerability**（[私密报告](https://github.com/Gz-Henxi/BlinkDesk/security/advisories/new)）提交，写清楚：

- 影响的版本；
- 怎么复现（步骤、需要的网络条件）；
- 可能造成的后果。

收到后会尽快回复，修好之前不会公开细节。

## 支持的版本

只修最新发布的版本。

## 安全设计简述

- 连接密码用 CPace（基于口令的密钥交换）验证，密码本身不在网上传；连上后逐包 XChaCha20-Poly1305 加密（[Monocypher](https://monocypher.org/)）。
- 不按对方网络地址拦人，靠密码和输错锁定：同一个地址 1 分钟输错 5 次锁 1 分钟，所有地址合计 30 次全部暂停 1 分钟。可用 `host.ini` 的 `[security] only_local=1` 只接受局域网。
- 没有服务器、没有账号；记住的密码用 Windows DPAPI 加密存在本机。
- 线上格式见 [docs/protocol.md](docs/protocol.md)。
