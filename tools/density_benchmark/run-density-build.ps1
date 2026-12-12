[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $Executable,

    [Parameter(Mandatory)]
    [string] $WorkDirectory
)

$ErrorActionPreference = 'Stop'
$executablePath = (Resolve-Path -LiteralPath $Executable).ProviderPath
$workPath = (Resolve-Path -LiteralPath $WorkDirectory).ProviderPath
$profiles = 'sparse-small', 'sparse-large', 'many'
$modes = 'build', 'read', 'write'
$attemptPath = Join-Path $workPath ('cadcontour-0631-sweep-' + [guid]::NewGuid().ToString('N'))
$startedUtc = [DateTime]::UtcNow.ToString('o')
$exeHash = (Get-FileHash -LiteralPath $executablePath -Algorithm SHA256).Hash

function Invoke-Trial {
    param([string] $Mode, [string] $Profile, [int] $Repeat)

    $line = & $executablePath $Mode $Profile $attemptPath
    if ($LASTEXITCODE -ne 0) {
        throw "$Profile / $Mode / repetition $Repeat failed with exit code $LASTEXITCODE"
    }

    $row = $line | ConvertFrom-Json
    if ($row.mode -ne $Mode -or $row.profile -ne $Profile) {
        throw "Unexpected trial result for $Profile / $Mode / repetition $Repeat"
    }
    $row | Add-Member -NotePropertyName repetition -NotePropertyValue $Repeat
    $row
}

New-Item -ItemType Directory -Path $attemptPath | Out-Null
try {
    $prepared = foreach ($profile in $profiles) {
        Invoke-Trial prepare $profile 0
    }

    $trials = foreach ($repeat in 0..3) {
        foreach ($profile in $profiles) {
            foreach ($mode in $modes) {
                Invoke-Trial $mode $profile $repeat
            }
        }
    }

    [ordered] @{
        startedUtc = $startedUtc
        executableSha256 = $exeHash.ToLowerInvariant()
        prepared = $prepared
        trials = $trials
    } | ConvertTo-Json -Depth 10
}
finally {
    foreach ($profile in $profiles) {
        foreach ($extension in '.pc2dcache', '.id') {
            $file = Join-Path $attemptPath ($profile + $extension)
            if (Test-Path -LiteralPath $file -PathType Leaf) {
                Remove-Item -LiteralPath $file
            }
        }
    }
    try {
        [IO.Directory]::Delete($attemptPath)
    }
    catch {
        Write-Warning "Benchmark retained files in $attemptPath. $($_.Exception.Message)"
    }
}
