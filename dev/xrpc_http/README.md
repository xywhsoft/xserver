# HTTP JSON-RPC 示例

选中 `xrpc` 扩展后，已有的 HTTP 服务可在 `POST /rpc` 分发 JSON-RPC 2.0 请求。示例的 `echo` 返回收到的 `params`，通知返回 HTTP 204，批量响应只包含需要答复的条目。服务绑定回环地址，Bearer 凭据在启动时从 `XS_RPC_TOKEN` 读取。

Windows 从仓库根目录执行：

```powershell
.\build.bat xrpc --output .build/xrpc-http/xs.exe
Copy-Item dev/xrpc_http/main.c,dev/xrpc_http/xs.json .build/xrpc-http
$env:XS_RPC_TOKEN = [Guid]::NewGuid().ToString('N')
.\.build\xrpc-http\xs.exe .\.build\xrpc-http\xs.json
```

Linux 从仓库根目录执行：

```bash
bash build.sh xrpc --output .build/xrpc-http/xs
cp dev/xrpc_http/main.c dev/xrpc_http/xs.json .build/xrpc-http/
export XS_RPC_TOKEN="$(python3 -c 'import secrets; print(secrets.token_hex(16))')"
.build/xrpc-http/xs .build/xrpc-http/xs.json
```

请求使用启动时设置的同一个令牌：

```powershell
Invoke-RestMethod http://127.0.0.1:8081/rpc -Method Post `
  -Headers @{ Authorization = "Bearer $env:XS_RPC_TOKEN" } `
  -ContentType application/json `
  -Body '{"jsonrpc":"2.0","method":"echo","params":[42],"id":1}'
```

```bash
curl -sS http://127.0.0.1:8081/rpc \
  -H "Authorization: Bearer $XS_RPC_TOKEN" \
  -H 'Content-Type: application/json' \
  --data '{"jsonrpc":"2.0","method":"echo","params":[42],"id":1}'
```

HTTP 请求体上限为 8 KiB，单批最多 16 项，完整响应上限 16 KiB。`echo` 在 HTTP 工作线程内同步完成。添加耗时方法时需要使用应用执行器，并管理取消、断连和结果期限。

从仓库根目录运行 `python tools/test_protocol_examples.py --exe <XS候选程序> xrpc`，检查完整 HTTP 请求、认证、分块输入、通知、批量、限额、超时和断连。
