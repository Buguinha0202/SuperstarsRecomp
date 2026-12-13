# SuperstarsRecomp Report Bridge (Vercel + Discord)

Ponte HTTPS simples e sem dependências externas para receber relatórios de crash/bug com 1 clique do jogo e encaminhar para um canal privado do Discord sem expor a URL do Webhook no executável.

## 1. Criar o Webhook no Discord (3 cliques)

1. No seu servidor do Discord, vá no canal onde deseja receber os relatórios (ex: `#bug-reports`) e clique na engrenagem **Editar canal**.
2. Vá em **Integrações** → **Webhooks** → **Novo Webhook**.
3. Dê um nome (ex: `SuperstarsRecomp Reporter`) e clique em **Copiar URL do Webhook**.

> Nunca coloque essa URL no código do jogo ou em commits do Git!

## 2. Publicar na Vercel (grátis via GitHub)

1. Acesse [vercel.com](https://vercel.com) e faça login com a sua conta do **GitHub**.
2. Clique em **Add New... → Project** e importe o repositório `Buguinha0202/SuperstarsRecomp`.
3. Em **Root Directory**, clique em **Edit** e selecione `tools/report-bridge`.
4. Em **Environment Variables**, adicione:
   - **Name:** `DISCORD_WEBHOOK_URL`
   - **Value:** *(cole a URL do Webhook copiada do Discord)*
5. Clique em **Deploy**.

Ao finalizar, a Vercel vai gerar um domínio como `https://superstarsrecomp-reports.vercel.app`.

## 3. Testar a ponte publicada

No PowerShell:

```powershell
Invoke-RestMethod -Uri "https://SEU-APP.vercel.app/api/health"
```

Deve retornar `ok: True` e `configured: True`.

Para testar um envio real para o Discord:

```powershell
$body = @{
  type = "bug"
  version = "v0.5.2"
  os = "Windows"
  gpu = "Test GPU"
  reason = "Smoke test da ponte"
  user_note = "Teste manual"
} | ConvertTo-Json

Invoke-RestMethod -Uri "https://SEU-APP.vercel.app/api/report" -Method Post -ContentType "application/json" -Headers @{ "X-Recomp-Client" = "SuperstarsRecomp" } -Body $body
```

## 4. Conectar no executável (`v0.5.2`)

Para compilar o jogo já apontando para a ponte em produção, configure o CMake com `-DNX_REPORT_ENDPOINT="https://SEU-APP.vercel.app/api/report"` (ou defina o padrão no `CMakeLists.txt`).

Para testes locais sem enviar nada ao Discord, rode o servidor em modo dry-run:

```powershell
$env:REPORT_DRY_RUN = "1"
node tools/report-bridge/server.mjs
```

E abra o jogo com `$env:NX_REPORT_ENDPOINT = "http://127.0.0.1:8787/api/report"`.
