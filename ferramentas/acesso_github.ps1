# Da ao Claude acesso de release no GitHub: instala o GitHub CLI (gh) e faz o login (voce digita/autoriza no navegador).
# Rode uma vez, num PowerShell normal:  powershell -ExecutionPolicy Bypass -File D:\AI_Claude\DLSS5-Overlay\ferramentas\acesso_github.ps1
$ErrorActionPreference = 'Stop'
if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
    winget install --id GitHub.cli -e --accept-source-agreements --accept-package-agreements
    $env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
}
$ErrorActionPreference = 'Continue' # no PowerShell 5.1 o aviso do gh no stderr virava erro fatal
cmd /c "gh auth status >nul 2>nul"
if ($LASTEXITCODE -ne 0) {
    # login pelo navegador; escopo repo basta para criar releases e enviar o zip
    gh auth login --hostname github.com --git-protocol https --web --scopes repo
}
gh auth status
"pronto: o Claude ja pode criar releases com o gh"
