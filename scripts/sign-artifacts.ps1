<#
.SYNOPSIS
    Authenticode SHA-256 code-signing helper for Mobile Game Streamer Toolkit binaries and installers.

.DESCRIPTION
    Signs Windows binaries (.dll, .exe) and PowerShell scripts (.ps1) with SHA-256 Authenticode
    signatures and RFC 3161 trusted timestamps using Windows SDK signtool.exe.

    Supported signing credential modes (evaluated in order):
      1. -CertificatePath <path.pfx>        (PFX file on disk; password via -CertificatePassword or $env:CODESIGN_PFX_PASSWORD)
      2. -CertificateBase64 <base64>        (Base64-encoded PFX, ideal for GitHub Actions secrets; decoded to temp and wiped in finally)
      3. -CertificateThumbprint <sha1>      (Certificate in CurrentUser\My or LocalMachine\My store, e.g., EV token / HSM)
      4. -CertificateSubject <subject>      (Subject name match in certificate store)
      5. -CreateDevCert                     (Explicitly generates a local self-signed development certificate for QA only)

    Never falls back to arbitrary test certificates installed on the machine.

.EXAMPLE
    .\scripts\sign-artifacts.ps1 -Files release\obs-scrcpy-source-1.0.0-windows-x64-Installer.exe -CertificatePath C:\certs\release.pfx

.EXAMPLE
    .\scripts\sign-artifacts.ps1 -Files build\RelWithDebInfo\obs-scrcpy-source.dll,build\RelWithDebInfo\obs-airplay-tether-helper.exe -CertificateThumbprint A1B2C3D4...
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string[]]$Files,

    [string]$CertificatePath = $env:CODESIGN_PFX_PATH,
    [string]$CertificateBase64 = $env:CODESIGN_PFX_BASE64,
    [string]$CertificatePassword = $env:CODESIGN_PFX_PASSWORD,
    [string]$CertificateThumbprint = $env:CODESIGN_CERT_THUMBPRINT,
    [string]$CertificateSubject = $env:CODESIGN_CERT_SUBJECT,
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [string]$FallbackTimestampUrl = "http://timestamp.sectigo.com",
    [string]$Description = "Mobile Game Streamer Toolkit",
    [string]$DescriptionUrl = "https://github.com/spectralAV/mobile-game-streamer-toolkit",
    [switch]$SkipTimestamp,
    [switch]$CreateDevCert,
    [switch]$SkipVerify
)

$ErrorActionPreference = "Stop"

function Resolve-SignToolPath {
    $cmd = Get-Command "signtool.exe" -ErrorAction SilentlyContinue
    if ($cmd) {
        return $cmd.Source
    }

    $kitsRoot = "C:\Program Files (x86)\Windows Kits\10\bin"
    if (Test-Path -LiteralPath $kitsRoot) {
        $candidates = Get-ChildItem -LiteralPath $kitsRoot -Directory -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName "x64\signtool.exe" } |
            Where-Object { Test-Path -LiteralPath $_ }
        if ($candidates -and $candidates.Count -gt 0) {
            return $candidates[0]
        }
        $direct = Join-Path $kitsRoot "x64\signtool.exe"
        if (Test-Path -LiteralPath $direct) {
            return $direct
        }
    }

    throw "signtool.exe was not found. Install the Windows 10/11 SDK Signing Tools."
}

function Invoke-SignFile {
    param(
        [string]$SignTool,
        [string]$FilePath,
        [string[]]$CredentialArgs,
        [string]$TsUrl,
        [bool]$UseTimestamp
    )

    $args = @("sign", "/fd", "SHA256")
    $args += $CredentialArgs
    if ($Description) {
        $args += @("/d", $Description)
    }
    if ($DescriptionUrl) {
        $args += @("/du", $DescriptionUrl)
    }
    if ($UseTimestamp -and $TsUrl) {
        $args += @("/tr", $TsUrl, "/td", "SHA256")
    }
    $args += $FilePath

    & $SignTool @args
    return $LASTEXITCODE
}

$resolvedFiles = @()
foreach ($file in $Files) {
    if (-not (Test-Path -LiteralPath $file)) {
        throw "File to sign does not exist: $file"
    }
    $resolvedFiles += (Resolve-Path -LiteralPath $file).Path
}

$signTool = Resolve-SignToolPath
Write-Host "Using signtool: $signTool" -ForegroundColor Cyan

$tempPfx = $null
$credArgs = @()
$isDevCert = $false

try {
    if ($CertificatePath) {
        if (-not (Test-Path -LiteralPath $CertificatePath)) {
            throw "Certificate PFX file not found: $CertificatePath"
        }
        $credArgs = @("/f", (Resolve-Path -LiteralPath $CertificatePath).Path)
        if ($CertificatePassword) {
            $credArgs += @("/p", $CertificatePassword)
        }
    } elseif ($CertificateBase64) {
        $tempPfx = Join-Path ([System.IO.Path]::GetTempPath()) ("obs-scrcpy-codesign-" + [Guid]::NewGuid().ToString("N") + ".pfx")
        $bytes = [Convert]::FromBase64String($CertificateBase64.Trim())
        [System.IO.File]::WriteAllBytes($tempPfx, $bytes)
        $credArgs = @("/f", $tempPfx)
        if ($CertificatePassword) {
            $credArgs += @("/p", $CertificatePassword)
        }
    } elseif ($CertificateThumbprint) {
        $cleanThumb = ($CertificateThumbprint -replace "\s+", "").ToUpperInvariant()
        $credArgs = @("/sha1", $cleanThumb)
    } elseif ($CertificateSubject) {
        $credArgs = @("/n", $CertificateSubject)
    } elseif ($CreateDevCert) {
        $isDevCert = $true
        $devSubject = "CN=Mobile Game Streamer Toolkit Dev"
        $existing = Get-ChildItem -Path "Cert:\CurrentUser\My" -CodeSigningCert -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -eq $devSubject -and $_.NotAfter -gt (Get-Date).AddDays(7) } |
            Select-Object -First 1
        if (-not $existing) {
            Write-Host "Creating local self-signed development code-signing certificate ($devSubject)..." -ForegroundColor Yellow
            $existing = New-SelfSignedCertificate `
                -Type CodeSigningCert `
                -Subject $devSubject `
                -CertStoreLocation "Cert:\CurrentUser\My" `
                -KeyAlgorithm RSA `
                -KeyLength 2048 `
                -HashAlgorithm SHA256 `
                -NotAfter (Get-Date).AddYears(2)
        }
        $credArgs = @("/sha1", $existing.Thumbprint)
    } else {
        throw "No code-signing credentials configured. Provide -CertificatePath, -CertificateBase64, -CertificateThumbprint, -CertificateSubject, or -CreateDevCert."
    }

    foreach ($target in $resolvedFiles) {
        Write-Host "Signing $target ..." -ForegroundColor Yellow
        $useTs = (-not $SkipTimestamp) -and (-not $isDevCert)
        $exitCode = Invoke-SignFile -SignTool $signTool -FilePath $target -CredentialArgs $credArgs -TsUrl $TimestampUrl -UseTimestamp $useTs
        if ($exitCode -ne 0 -and $useTs -and $FallbackTimestampUrl) {
            Write-Warning "Primary timestamp server ($TimestampUrl) failed; retrying with $FallbackTimestampUrl..."
            $exitCode = Invoke-SignFile -SignTool $signTool -FilePath $target -CredentialArgs $credArgs -TsUrl $FallbackTimestampUrl -UseTimestamp $true
        }
        if ($exitCode -ne 0) {
            throw "signtool failed with exit code $exitCode for $target"
        }

        if (-not $SkipVerify) {
            if ($isDevCert) {
                $sig = Get-AuthenticodeSignature -LiteralPath $target
                if (-not $sig.SignerCertificate) {
                    throw "Signature verification failed (no signer certificate attached) for $target"
                }
                Write-Host "  Signed (dev self-signed): $($sig.SignerCertificate.Subject) [$($sig.Status)]" -ForegroundColor Green
            } else {
                & $signTool verify /pa /v $target | Out-Null
                if ($LASTEXITCODE -ne 0) {
                    throw "Authenticode chain verification failed (signtool verify /pa) for $target"
                }
                $sig = Get-AuthenticodeSignature -LiteralPath $target
                Write-Host "  Verified: $($sig.SignerCertificate.Subject) (Status=$($sig.Status))" -ForegroundColor Green
            }
        }
    }
} finally {
    if ($tempPfx -and (Test-Path -LiteralPath $tempPfx)) {
        try {
            $zeros = New-Object byte[] 4096
            [System.IO.File]::WriteAllBytes($tempPfx, $zeros)
        } catch {
        }
        Remove-Item -LiteralPath $tempPfx -Force -ErrorAction SilentlyContinue
    }
}
