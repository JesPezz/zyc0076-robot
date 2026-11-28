# Manejo del robot por WiFi: pulsos de orden, capturas y diagnostico.
#
#   . .\tools\robot.ps1 192.168.1.212     (el punto delante es importante)
#   rb-go fwd 800                         avanza 800 ms y frena
#   rb-snap paso1                         guarda una foto en logs\explore-<hora>\
#   rb-diff paso1 paso2                   dice cuanto cambio la escena (0 = quieto)
#   rb-diag                               imprime /diag en JSON
#   rb-logs 30                            ultimas 30 lineas del log
#
# No hay endpoint de velocidad: el robot anda hasta que recibe `o=0`, por eso
# todo se hace en pulsos. Un giro de 1,7-1,8 s equivale a ~90 grados.
# `dist_cm` NO sirve para frenar: el HC-SR04 va en el servo que barre.

param(
    [Parameter(Position = 0)][string]$Ip = '192.168.1.212'
)

$global:RbIp = $Ip
$global:RbDir = Join-Path (Join-Path (Split-Path -Parent $PSScriptRoot) 'logs') ('explore-' + (Get-Date -Format 'yyyyMMdd-HHmm'))
$global:RbFrame = $null

function rb-orden([string]$o) {
    switch ($o) {
        'stop'  { return 0 }
        'fwd'   { return 92 }
        'back'  { return 163 }
        'left'  { return 149 }
        'right' { return 106 }
        'ccw'   { return 172 }
        'cw'    { return 83 }
        default {
            if ($o -match '^\d+$') { return [int]$o }
            throw "orden desconocida: $o"
        }
    }
}

function rb-cmd([int]$o) {
    try {
        $r = Invoke-WebRequest -Uri "http://$($global:RbIp)/c?o=$o" -TimeoutSec 4 -UseBasicParsing
        return $r.Content
    } catch {
        Write-Host "  ! sin respuesta al orden $o : $($_.Exception.Message)" -ForegroundColor Red
        return ''
    }
}

function rb-go([string]$o, [int]$Ms = 500) {
    $n = rb-orden $o
    rb-cmd $n | Out-Null
    Start-Sleep -Milliseconds $Ms
    rb-cmd 0 | Out-Null
    Start-Sleep -Milliseconds 700
    Write-Host ("  {0} ({1}) {2} ms -> stop" -f $o, $n, $Ms) -ForegroundColor DarkGray
}

function rb-snap([string]$Nombre = ('f' + (Get-Date -Format 'HHmmss'))) {
    if (-not (Test-Path -LiteralPath $global:RbDir)) {
        New-Item -ItemType Directory -Path $global:RbDir -Force | Out-Null
    }
    $raw = Join-Path $env:TEMP "rb-$Nombre.mjpg"
    $jpg = Join-Path $global:RbDir "$Nombre.jpg"
    & curl.exe -s --max-time 6 -o $raw "http://$($global:RbIp):81/stream" | Out-Null
    if (-not (Test-Path -LiteralPath $raw)) { Write-Host "  ! no llego frame" -ForegroundColor Red; return $null }

    # El archivo trae varios JPEG seguidos: cortar en el PRIMER FF D9, si no
    # se escribe un JPEG gigante con los frames pegados.
    $b = [IO.File]::ReadAllBytes($raw)
    $s = -1
    for ($i = 0; $i -lt $b.Length - 1; $i++) { if ($b[$i] -eq 0xFF -and $b[$i + 1] -eq 0xD8) { $s = $i; break } }
    if ($s -lt 0) { Write-Host "  ! sin cabecera JPEG" -ForegroundColor Red; return $null }
    $e = -1
    for ($i = $s + 2; $i -lt $b.Length - 1; $i++) { if ($b[$i] -eq 0xFF -and $b[$i + 1] -eq 0xD9) { $e = $i + 2; break } }
    if ($e -le $s) { Write-Host "  ! JPEG incompleto" -ForegroundColor Red; return $null }
    [IO.File]::WriteAllBytes($jpg, $b[$s..($e - 1)])
    Remove-Item -LiteralPath $raw -ErrorAction SilentlyContinue

    $global:RbFrame = $jpg
    Write-Host ("  foto {0} ({1} B)" -f $jpg, ($e - $s)) -ForegroundColor DarkGray
    return $jpg
}

function rb-diff([string]$A, [string]$B) {
    Add-Type -AssemblyName System.Drawing
    $ra = Join-Path $global:RbDir "$A.jpg"
    $rb = Join-Path $global:RbDir "$B.jpg"
    if (-not (Test-Path -LiteralPath $ra) -or -not (Test-Path -LiteralPath $rb)) {
        Write-Host "  ! falta una foto (no hay nada que comparar)" -ForegroundColor Red
        return $null
    }
    $ia = [System.Drawing.Bitmap]::FromFile($ra)
    $ib = [System.Drawing.Bitmap]::FromFile($rb)
    $sum = 0
    $n = 0
    for ($y = 0; $y -lt $ia.Height; $y += 4) {
        for ($x = 0; $x -lt $ia.Width; $x += 4) {
            $pa = $ia.GetPixel($x, $y)
            $pb = $ib.GetPixel($x, $y)
            $sum += [math]::Abs($pa.R - $pb.R) + [math]::Abs($pa.G - $pb.G) + [math]::Abs($pa.B - $pb.B)
            $n++
        }
    }
    $ia.Dispose()
    $ib.Dispose()
    $d = [math]::Round($sum / (3 * $n), 2)
    Write-Host ("  diff {0} -> {1}: {2} (quieto < 10, movimiento > 30)" -f $A, $B, $d) -ForegroundColor DarkGray
    return $d
}

function rb-diag() {
    (Invoke-WebRequest -Uri "http://$($global:RbIp)/diag" -TimeoutSec 6 -UseBasicParsing).Content
}

function rb-logs([int]$N = 30) {
    $t = (Invoke-WebRequest -Uri "http://$($global:RbIp)/logs" -TimeoutSec 8 -UseBasicParsing).Content
    ($t -split "`n") | Select-Object -Last $N
}

Write-Host "robot en http://$($global:RbIp)  fotos -> $($global:RbDir)" -ForegroundColor Green
Write-Host "ordenes: fwd back left right ccw cw stop   ejemplo: rb-go fwd 800" -ForegroundColor DarkGray
