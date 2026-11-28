# Monitor del log del robot SIN CABLE (sink TCP del firmware, puerto 83).
#
#   .\tools\wifilog.ps1 192.168.1.50
#   .\tools\wifilog.ps1 192.168.1.50 -Out logs\prueba.txt
#
# Al conectar recibe el historial del anillo RAM y despues cada linea al vuelo.
# Si el robot se reinicia o cambia de red, reintenta solo cada 2 s.
# Ctrl+C para salir.
param(
    [Parameter(Mandatory = $true, Position = 0)][string]$Ip,
    [int]$Port = 83,
    [string]$Out
)

$ErrorActionPreference = 'Stop'

if (-not $Out) {
    $dir = Join-Path (Split-Path -Parent $PSScriptRoot) 'logs'
    $Out = Join-Path $dir ('robot-' + (Get-Date -Format 'yyyyMMdd-HHmm') + '.txt')
}
$dirOut = Split-Path -Parent $Out
if ($dirOut -and -not (Test-Path -LiteralPath $dirOut)) {
    New-Item -ItemType Directory -Path $dirOut | Out-Null
}

Write-Host "Guardando en: $Out" -ForegroundColor DarkGray

while ($true) {
    $client = $null
    try {
        $client = [System.Net.Sockets.TcpClient]::new()
        $task = $client.ConnectAsync($Ip, $Port)
        if (-not $task.Wait(4000)) { throw "timeout a ${Ip}:${Port}" }
        if (-not $client.Connected) { throw "no conecta a ${Ip}:${Port}" }

        $client.NoDelay = $true
        $stream = $client.GetStream()
        $buf = New-Object byte[] 4096
        $dec = [System.Text.Encoding]::UTF8.GetDecoder()

        Write-Host "== conectado a ${Ip}:${Port} (Ctrl+C para salir) ==" -ForegroundColor Green

        while ($true) {
            $n = $stream.Read($buf, 0, $buf.Length)
            if ($n -le 0) { break }
            $chars = New-Object char[] ($dec.GetCharCount($buf, 0, $n))
            [void]$dec.GetChars($buf, 0, $n, $chars, 0)
            $text = -join $chars
            Write-Host $text -NoNewline
            Add-Content -LiteralPath $Out -Value $text -NoNewline -Encoding UTF8
        }
        Write-Host "`n== el robot cerro la conexion ==" -ForegroundColor Yellow
    } catch {
        Write-Host "== $($_.Exception.Message); reintento en 2 s ==" -ForegroundColor Yellow
    } finally {
        if ($client) { $client.Dispose() }
    }
    Start-Sleep -Seconds 2
}
