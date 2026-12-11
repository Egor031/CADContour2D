#requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateSet('Initialize', 'Status', 'Start', 'Finish', 'Accept')]
    [string] $Action,
    [ValidatePattern('^[0-9a-f]{32}$')]
    [string] $RunId,
    [ValidateSet('implement', 'implement-partial', 'split', 'review', 'recheck', 'fix', 'revise', 'wait', 'pass', 'retry')]
    [string] $Outcome,
    [string] $Commit
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$queue = Join-Path $repo '.development-queue'
$statePath = Join-Path $queue 'state.json'
$activePath = Join-Path $queue 'active.json'

function Read-Json([string] $Path) {
    if ([IO.File]::Exists($Path)) {
        Get-Content -LiteralPath $Path -Raw -Encoding UTF8 | ConvertFrom-Json
    }
}

function Write-Json([string] $Path, $Value) {
    $temporary = "$Path.$([Guid]::NewGuid().ToString('N')).tmp"
    $backup = "$temporary.bak"
    try {
        [IO.File]::WriteAllText($temporary, (ConvertTo-Json -InputObject $Value -Depth 10))
        if ([IO.File]::Exists($Path)) {
            for ($attempt = 1; $attempt -le 3; $attempt++) {
                try {
                    [IO.File]::Replace($temporary, $Path, $backup)
                    break
                } catch [IO.IOException] {
                    # These Win32 failures preserve the original paths for a retry.
                    $win32Error = $_.Exception.GetBaseException().HResult -band 0xffff
                    if ($attempt -eq 3 -or $win32Error -notin @(32, 33, 1175)) { throw }
                    Start-Sleep -Milliseconds 100
                }
            }
            [IO.File]::Delete($backup)
        } else {
            [IO.File]::Move($temporary, $Path)
        }
    } finally {
        [IO.File]::Delete($temporary)
    }
}

function Invoke-Git([string[]] $Arguments) {
    $output = & git -C $repo @Arguments
    if ($LASTEXITCODE -ne 0) { throw "Git failed: $($Arguments -join ' ')" }
    $output
}

function Get-AnswerHash([string] $Path) {
    if ([IO.File]::Exists($Path) -and -not [string]::IsNullOrWhiteSpace([IO.File]::ReadAllText($Path))) {
        (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
    }
}

function Write-Result($Value) {
    ConvertTo-Json -InputObject $Value -Depth 10
}

function Reset-Stage($State, [string] $Base) {
    $State.phase = 'specify'
    $State.base = $Base
    $State.partial = $false
    $State.allowDirty = $false
    $State.specification = $null
    $State.implementation = $null
    $State.review = $null
    $State.lastReport = $null
    $State.answerHash = $null
}

function Complete-Stage($State, [bool] $Accepted) {
    $State.completed += [pscustomobject]@{
        stage = $State.stages[$State.index].id
        commit = $State.head
        review = $State.review
        ownerAccepted = $Accepted
    }
    $State.index++
    Reset-Stage $State $State.head
    if ($State.index -eq $State.stages.Count) { $State.phase = 'complete' }
}

if ($Action -eq 'Status') {
    Write-Result @{ state = Read-Json $statePath; active = Read-Json $activePath }
    return
}

if ((Invoke-Git @('symbolic-ref', '--quiet', '--short', 'HEAD')) -cne 'codex/development') {
    throw 'Use the dedicated codex/development checkout.'
}
if ($Action -eq 'Initialize') {
    if (-not [IO.Directory]::Exists($queue)) { [void] [IO.Directory]::CreateDirectory($queue) }
} elseif (-not [IO.File]::Exists($statePath)) {
    throw 'Initialize the queue in the dedicated checkout first.'
}

# The OS lock serializes short state updates. The active record reserves the checkout across tool calls.
try {
    $guard = [IO.File]::Open((Join-Path $queue 'state.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
} catch [IO.IOException] {
    $win32Error = $_.Exception.GetBaseException().HResult -band 0xffff
    if ($Action -ne 'Start' -or $win32Error -notin @(32, 33)) { throw }
    Write-Result @{ status = 'busy' }
    return
}
try {
    $state = Read-Json $statePath
    $active = Read-Json $activePath
    $head = Invoke-Git @('rev-parse', '--verify', 'HEAD')
    $dirty = [bool] (Invoke-Git @('status', '--porcelain', '--untracked-files=normal'))

    if ($Action -eq 'Initialize') {
        if ($null -ne $state -or $null -ne $active) { throw 'The queue already exists.' }
        if ($dirty) { throw 'Start with a clean checkout.' }
        $stages = @(1..8 | ForEach-Object {
            [pscustomobject]@{
                id = "06.$_"; answerStage = "06.$_"; ownerAcceptance = ($_ -eq 8); parentSpecification = $null
            }
        })
        $stages += @(7..20 | ForEach-Object {
            $stageId = '{0:00}' -f $_
            [pscustomobject]@{
                id = $stageId; answerStage = $stageId; ownerAcceptance = ($_ -eq 20); parentSpecification = $null
            }
        })
        $state = [pscustomobject]@{
            stages = $stages; index = 0; phase = 'specify'; head = $head; base = $head
            partial = $false; allowDirty = $false; specification = $null; implementation = $null
            review = $null; lastReport = $null; answerHash = $null; lastRun = $null; completed = @()
        }
        Write-Json $statePath $state
        Write-Result @{ status = 'initialized'; stage = $stages[0].id; head = $head }
        return
    }

    if ($Action -eq 'Start' -and $null -ne $active) {
        Write-Result @{ status = 'busy'; active = $active }
        return
    }
    if ($Action -eq 'Accept' -and $null -ne $active) { throw 'A run is active.' }

    if ($Action -eq 'Finish') {
        if (-not $RunId -or $null -eq $active -or $active.id -cne $RunId) {
            throw 'The run ID does not own the active reservation.'
        }
        if ($state.lastRun -eq $RunId) {
            [IO.File]::Delete($activePath)
            Write-Result @{ status = 'saved'; head = $state.head; phase = $state.phase }
            return
        }
    } elseif ($head -ne $state.head -or ($dirty -and -not $state.allowDirty)) {
        throw 'Unexpected HEAD or tracked/untracked edits in the queue checkout.'
    }

    if ($state.phase -eq 'complete') {
        if ($Action -ne 'Start') { throw 'The queue is complete.' }
        Write-Result @{ status = 'complete'; head = $state.head }
        return
    }
    $stage = $state.stages[$state.index]

    if ($Action -eq 'Accept') {
        if ($state.phase -ne 'accept' -or $Commit -cne $state.head) {
            throw 'Owner acceptance requires the full SHA of the candidate awaiting acceptance.'
        }
        Complete-Stage $state $true
        Write-Json $statePath $state
        Write-Result @{ status = 'accepted'; stage = $stage.id; head = $head }
        return
    }

    if ($Action -eq 'Start') {
        if ($state.phase -eq 'accept') {
            Write-Result @{ status = 'awaiting-acceptance'; stage = $stage.id; head = $head; review = $state.review }
            return
        }
        $stageDirectory = Join-Path $queue $stage.id
        $answers = Join-Path (Join-Path $queue $stage.answerStage) 'answers.md'
        $answerHash = Get-AnswerHash $answers
        $role = $state.phase
        if ($role -eq 'wait') {
            if (-not $answerHash -or $answerHash -eq $state.answerHash) {
                Write-Result @{ status = 'awaiting-answer'; stage = $stage.id; questions = $state.lastReport; answers = $answers }
                return
            }
            $role = 'specify'
        }
        $id = [Guid]::NewGuid().ToString('N')
        $runDirectory = Join-Path $stageDirectory $id
        [void] [IO.Directory]::CreateDirectory($runDirectory)
        $active = [pscustomobject]@{
            status = 'started'; id = $id; stage = $stage.id; role = $role; head = $head; base = $state.base
            report = Join-Path $runDirectory 'report.md'; subtasks = Join-Path $runDirectory 'subtasks.json'
            answers = $answers; answerHash = $answerHash; parentSpecification = $stage.parentSpecification
            specification = $state.specification; implementation = $state.implementation
            review = $state.review; lastReport = $state.lastReport; partial = $state.partial
        }
        Write-Json $activePath $active
        Write-Result $active
        return
    }

    if (-not [IO.File]::Exists($active.report) -or [string]::IsNullOrWhiteSpace([IO.File]::ReadAllText($active.report))) {
        throw 'Save a nonempty run report first.'
    }
    $allowed = @{
        specify = @('implement', 'implement-partial', 'split', 'recheck', 'wait', 'retry')
        implement = @('review', 'revise', 'retry')
        review = @('fix', 'revise', 'pass', 'retry')
    }
    if ($Outcome -notin $allowed[$active.role]) { throw 'Invalid outcome for the active role.' }
    if ($Outcome -in @('review', 'recheck', 'fix', 'revise', 'pass') -and $Commit -cne $head) {
        throw 'Supply the full SHA of the candidate currently checked out.'
    }
    if ($Outcome -eq 'recheck' -and (-not $state.implementation -or -not $state.review -or $state.partial)) {
        throw 'Recheck requires an existing full implementation and a review report.'
    }

    if ($Outcome -eq 'review') {
        if ($head -eq $active.head -or $dirty) { throw 'Review requires a new committed result and a clean checkout.' }
        Invoke-Git @('merge-base', '--is-ancestor', $active.head, $head)
        if ((Invoke-Git @('rev-list', '--count', '--merges', "$($active.head)..$head")) -ne '0') {
            throw 'The result must extend the queue branch without merges.'
        }
    } elseif ($head -ne $active.head -or ($dirty -and ($Outcome -ne 'retry' -or $active.role -ne 'implement'))) {
        throw 'The result must preserve the reserved HEAD and checkout state.'
    }

    $state.lastRun = $RunId
    $state.lastReport = $active.report
    $state.allowDirty = $dirty
    switch ($Outcome) {
        { $_ -in @('implement', 'implement-partial') } {
            $state.specification = $active.report
            $state.partial = ($Outcome -eq 'implement-partial')
            $state.phase = 'implement'
        }
        'split' {
            if (-not [IO.File]::Exists($active.subtasks)) { throw 'Save the ordered subtask IDs first.' }
            $subtasks = [IO.File]::ReadAllText($active.subtasks).Trim()
            if (-not $subtasks.StartsWith('[')) { throw 'Subtask IDs must be a JSON array.' }
            $parsedSubtasks = ConvertFrom-Json -InputObject $subtasks
            $ids = @($parsedSubtasks)
            if ($ids.Count -lt 2) { throw 'A split requires at least two subtasks.' }
            $children = @(for ($i = 0; $i -lt $ids.Count; $i++) {
                if ($ids[$i] -isnot [string] -or $ids[$i] -cne "$($stage.id).$($i + 1)") {
                    throw 'Use consecutive child IDs under the current stage.'
                }
                [pscustomobject]@{
                    id = $ids[$i]; answerStage = $stage.answerStage
                    ownerAcceptance = ($stage.ownerAcceptance -and ($i -eq $ids.Count - 1))
                    parentSpecification = $active.report
                }
            })
            $state.stages = @($state.stages | Select-Object -First $state.index) + $children +
                @($state.stages | Select-Object -Skip ($state.index + 1))
            Reset-Stage $state $state.base
        }
        'wait' {
            $state.answerHash = $active.answerHash
            $state.phase = 'wait'
        }
        'review' {
            $state.head = $head
            $state.implementation = $active.report
            $state.phase = 'review'
        }
        'recheck' {
            $state.specification = $active.report
            $state.phase = 'review'
        }
        'fix' {
            $state.review = $active.report
            $state.phase = 'implement'
        }
        'revise' {
            if ($active.role -eq 'review') { $state.review = $active.report }
            $state.phase = 'specify'
        }
        'pass' {
            $state.review = $active.report
            if ($state.partial) {
                $state.phase = 'specify'
            } elseif ($stage.ownerAcceptance) {
                $state.phase = 'accept'
            } else {
                Complete-Stage $state $false
            }
        }
        'retry' { }
    }
    Write-Json $statePath $state
    [IO.File]::Delete($activePath)
    Write-Result @{ status = 'saved'; stage = $stage.id; phase = $state.phase; head = $state.head }
} finally {
    $guard.Dispose()
}
