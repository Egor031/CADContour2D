[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$sourceRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).ProviderPath
$buildRoot = Join-Path $sourceRoot 'build'
if (-not (Test-Path -LiteralPath $buildRoot)) {
    New-Item -ItemType Directory -Path $buildRoot | Out-Null
}
$buildDirectory = Get-Item -LiteralPath $buildRoot
if (-not $buildDirectory.PSIsContainer -or ($buildDirectory.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw "Expected a regular fixture parent directory at $buildRoot"
}

$fixtureRoot = Join-Path $buildDirectory.FullName ('development-queue-test-' + [Guid]::NewGuid().ToString('N'))
$controller = Join-Path $fixtureRoot 'tools\development_queue\queue.ps1'
$shellName = if ($PSVersionTable.PSEdition -eq 'Core') { 'pwsh.exe' } else { 'powershell.exe' }
$shellPath = Join-Path $PSHOME $shellName
$utf8 = [Text.UTF8Encoding]::new($false)

function Assert-Equal($Actual, $Expected, [string] $Context) {
    if ($Actual -cne $Expected) {
        throw "${Context}: expected '$Expected', got '$Actual'"
    }
}

function Invoke-Git([string[]] $Arguments) {
    $result = & git -C $fixtureRoot @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Fixture Git command failed: git $Arguments"
    }
    $result
}

function Invoke-Queue([string[]] $Arguments, [switch] $Reject) {
    $ErrorActionPreference = 'Continue'
    $result = (& $shellPath -NoLogo -NoProfile -File $controller @Arguments 2>&1 | Out-String).Trim()
    $exitCode = $LASTEXITCODE
    if ($Reject) {
        if ($exitCode -eq 0) {
            throw "Queue unexpectedly accepted $Arguments. Output: $result"
        }
        return
    }
    if ($exitCode -ne 0) {
        throw "Queue failed for $Arguments. Output: $result"
    }
    ConvertFrom-Json -InputObject $result -ErrorAction Stop
}

function Start-QueueRun([string] $Stage, [string] $Role) {
    $run = Invoke-Queue @('-Action', 'Start')
    Assert-Equal $run.status 'started' 'Start status'
    Assert-Equal $run.stage $Stage 'Stage'
    Assert-Equal $run.role $Role 'Role'
    if ($run.id -cnotmatch '^[0-9a-f]{32}$') {
        throw "Invalid run ID $($run.id)"
    }
    Assert-Equal $run.head (Invoke-Git @('rev-parse', 'HEAD')) 'Run HEAD'
    $run
}

function Finish-QueueRun($Run, [string] $Outcome, [string] $Commit) {
    [IO.File]::WriteAllText($Run.report, "Fixture evidence for $($Run.role) and $Outcome.`r`n", $utf8)
    $arguments = @('-Action', 'Finish', '-RunId', $Run.id, '-Outcome', $Outcome)
    if ($Commit) {
        $arguments += @('-Commit', $Commit)
    }
    $result = Invoke-Queue $arguments
    Assert-Equal $result.status 'saved' 'Finish status'
}

function New-FixtureCommit([string] $Description) {
    [IO.File]::AppendAllText((Join-Path $fixtureRoot 'fixture.txt'), "$Description`r`n", $utf8)
    Invoke-Git @('add', '--', 'fixture.txt')
    Invoke-Git @('commit', '--quiet', '-m', $Description)
    Invoke-Git @('rev-parse', 'HEAD')
}

function Complete-QueueStage([string] $Stage) {
    $specification = Start-QueueRun $Stage 'specify'
    Finish-QueueRun $specification 'implement'
    $implementation = Start-QueueRun $Stage 'implement'
    $commit = New-FixtureCommit "Implement $Stage"
    Finish-QueueRun $implementation 'review' $commit
    $review = Start-QueueRun $Stage 'review'
    Finish-QueueRun $review 'pass' $commit
    $commit
}

New-Item -ItemType Directory -Path $fixtureRoot | Out-Null
try {
    New-Item -ItemType Directory -Path (Split-Path -Parent $controller) | Out-Null
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'queue.ps1') -Destination $controller
    Copy-Item -LiteralPath (Join-Path $sourceRoot '.gitignore') -Destination $fixtureRoot
    $fixtureDocs = Join-Path $fixtureRoot 'docs'
    New-Item -ItemType Directory -Path $fixtureDocs | Out-Null
    Copy-Item -LiteralPath (Join-Path $sourceRoot 'docs\implementation-plan.md') -Destination $fixtureDocs
    Invoke-Git @('init', '--quiet', '--initial-branch=main')
    Invoke-Git @('config', '--local', 'user.name', 'Queue Test')
    Invoke-Git @('config', '--local', 'user.email', 'queue-test@example.invalid')
    Invoke-Git @('config', '--local', 'core.autocrlf', 'false')
    Invoke-Git @('config', '--local', 'commit.gpgsign', 'false')
    Invoke-Git @('config', '--local', 'core.hooksPath', '.git/hooks-fixture')
    Invoke-Git @('add', '--', '.')
    Invoke-Git @('commit', '--quiet', '-m', 'Initialize queue fixture')

    Push-Location -LiteralPath $fixtureRoot
    try {
        Invoke-Queue @('-Action', 'Initialize') -Reject
        Invoke-Git @('switch', '--quiet', '-c', 'codex/development')
        $dirtyPath = Join-Path $fixtureRoot 'dirty.txt'
        [IO.File]::WriteAllText($dirtyPath, 'untracked', $utf8)
        Invoke-Queue @('-Action', 'Initialize') -Reject
        Remove-Item -LiteralPath $dirtyPath
        Invoke-Queue @('-Action', 'Initialize') | Out-Null
        $initialStages = (Invoke-Queue @('-Action', 'Status')).state.stages
        Assert-Equal ($initialStages.id -join ',') '06.1,06.2,06.3,06.4,06.5,06.6,06.7,06.8,07,08,09,10,11,12,13,14,15,16,17,18,19,20' 'Roadmap order'
        Assert-Equal $initialStages[-1].ownerAcceptance $true 'Final acceptance gate'

        $stateLockPath = Join-Path $fixtureRoot '.development-queue\state.lock'
        $stateLock = [IO.File]::Open($stateLockPath, 'Open', 'ReadWrite', 'None')
        try {
            Assert-Equal (Invoke-Queue @('-Action', 'Start')).status 'busy' 'Concurrent state update'
        } finally {
            $stateLock.Dispose()
        }
        $specification = Start-QueueRun '06.1' 'specify'
        Assert-Equal (Invoke-Queue @('-Action', 'Start')).status 'busy' 'Active run lock'
        Assert-Equal (Invoke-Queue @('-Action', 'Status')).active.id $specification.id 'Lock owner'
        Invoke-Queue @('-Action', 'Finish', '-RunId', '../invalid', '-Outcome', 'wait') -Reject
        Invoke-Queue @('-Action', 'Finish', '-RunId', $specification.id, '-Outcome', 'wait') -Reject
        [IO.File]::WriteAllText($specification.report, 'Fixture question', $utf8)
        $foreignRunId = [Guid]::NewGuid().ToString('N')
        Invoke-Queue @('-Action', 'Finish', '-RunId', $foreignRunId, '-Outcome', 'wait') -Reject
        Invoke-Queue @('-Action', 'Finish', '-RunId', $specification.id, '-Outcome', 'pass') -Reject
        Finish-QueueRun $specification 'wait'
        Assert-Equal (Invoke-Queue @('-Action', 'Start')).status 'awaiting-answer' 'Unanswered question'
        [IO.File]::WriteAllText($specification.answers, 'Fixture answer', $utf8)

        $specification = Start-QueueRun '06.1' 'specify'
        Finish-QueueRun $specification 'implement-partial'
        $implementation = Start-QueueRun '06.1' 'implement'
        Assert-Equal $implementation.specification $specification.report 'Specification handoff'
        Finish-QueueRun $implementation 'revise' $implementation.head
        $specification = Start-QueueRun '06.1' 'specify'
        Assert-Equal $specification.lastReport $implementation.report 'Implementation request to revise'
        Finish-QueueRun $specification 'implement-partial'
        $implementation = Start-QueueRun '06.1' 'implement'
        [IO.File]::WriteAllText($implementation.report, 'Fixture implementation evidence', $utf8)
        Invoke-Queue @('-Action', 'Finish', '-RunId', $implementation.id, '-Outcome', 'review', '-Commit', $implementation.base) -Reject
        [IO.File]::AppendAllText((Join-Path $fixtureRoot 'fixture.txt'), "`r`nUncommitted progress`r`n", $utf8)
        Finish-QueueRun $implementation 'retry'
        $retryReport = $implementation.report
        $implementation = Start-QueueRun '06.1' 'implement'
        Assert-Equal $implementation.lastReport $retryReport 'Interrupted implementation handoff'
        $partialCommit = New-FixtureCommit 'Implement independent work'
        Invoke-Queue @('-Action', 'Finish', '-RunId', $implementation.id, '-Outcome', 'review') -Reject
        Finish-QueueRun $implementation 'review' $partialCommit
        $review = Start-QueueRun '06.1' 'review'
        Assert-Equal $review.implementation $implementation.report 'Implementation handoff'
        Finish-QueueRun $review 'pass' $partialCommit

        $specification = Start-QueueRun '06.1' 'specify'
        Finish-QueueRun $specification 'implement'
        $implementation = Start-QueueRun '06.1' 'implement'
        $firstCommit = New-FixtureCommit 'Implement remaining work'
        Finish-QueueRun $implementation 'review' $firstCommit
        $review = Start-QueueRun '06.1' 'review'
        Finish-QueueRun $review 'revise' $firstCommit
        $specification = Start-QueueRun '06.1' 'specify'
        Assert-Equal $specification.review $review.report 'Review request to revise'
        Finish-QueueRun $specification 'recheck' $firstCommit
        $review = Start-QueueRun '06.1' 'review'
        Assert-Equal $review.specification $specification.report 'Revised specification handoff'
        Assert-Equal $review.head $firstCommit 'Recheck same candidate'
        Finish-QueueRun $review 'fix' $firstCommit
        $implementation = Start-QueueRun '06.1' 'implement'
        Assert-Equal $implementation.review $review.report 'Review findings handoff'
        $fixedCommit = New-FixtureCommit 'Fix review findings'
        Finish-QueueRun $implementation 'review' $fixedCommit
        $review = Start-QueueRun '06.1' 'review'
        [IO.File]::WriteAllText($review.report, 'Fixture review evidence', $utf8)
        Invoke-Queue @('-Action', 'Finish', '-RunId', $review.id, '-Outcome', 'pass', '-Commit', $firstCommit) -Reject
        Finish-QueueRun $review 'pass' $fixedCommit

        $specification = Start-QueueRun '06.2' 'specify'
        Assert-Equal $specification.base $fixedCommit 'Reviewed work becomes the next stage base'
        [IO.File]::WriteAllText($specification.report, 'Fixture parent specification', $utf8)
        [IO.File]::WriteAllText($specification.subtasks, '["06.3.1","06.2.2"]', $utf8)
        Invoke-Queue @('-Action', 'Finish', '-RunId', $specification.id, '-Outcome', 'split') -Reject
        [IO.File]::WriteAllText($specification.subtasks, '["06.2.1",["06.2.2"]]', $utf8)
        Invoke-Queue @('-Action', 'Finish', '-RunId', $specification.id, '-Outcome', 'split') -Reject
        [IO.File]::WriteAllText($specification.subtasks, '["06.2.1","06.2.2"]', $utf8)
        Finish-QueueRun $specification 'split'
        $firstChild = Start-QueueRun '06.2.1' 'specify'
        Assert-Equal $firstChild.parentSpecification $specification.report 'Parent specification handoff'
        Assert-Equal $firstChild.answers $specification.answers 'Stage-level answers handoff'
        Finish-QueueRun $firstChild 'implement'
        $implementation = Start-QueueRun '06.2.1' 'implement'
        $firstChildCommit = New-FixtureCommit 'Implement 06.2.1'
        Finish-QueueRun $implementation 'review' $firstChildCommit
        Finish-QueueRun (Start-QueueRun '06.2.1' 'review') 'pass' $firstChildCommit
        Complete-QueueStage '06.2.2' | Out-Null
        foreach ($stage in @('06.3', '06.4', '06.5', '06.6', '06.7')) {
            Complete-QueueStage $stage | Out-Null
        }
        $specification = Start-QueueRun '06.8' 'specify'
        [IO.File]::WriteAllText($specification.subtasks, '["06.8.1","06.8.2"]', $utf8)
        Finish-QueueRun $specification 'split'
        Complete-QueueStage '06.8.1' | Out-Null
        $acceptanceCommit = Complete-QueueStage '06.8.2'
        Assert-Equal (Invoke-Queue @('-Action', 'Start')).status 'awaiting-acceptance' 'Acceptance gate'
        Invoke-Queue @('-Action', 'Accept', '-Commit', $firstChildCommit) -Reject
        Invoke-Queue @('-Action', 'Accept', '-Commit', $acceptanceCommit) | Out-Null
        $nextSpecification = Start-QueueRun '07' 'specify'
        Assert-Equal $nextSpecification.base $acceptanceCommit 'Continuation after owner acceptance'
    } finally {
        Pop-Location
    }
} finally {
    if (Test-Path -LiteralPath $fixtureRoot) {
        $fixture = Get-Item -LiteralPath $fixtureRoot
        if ($fixture.FullName -cne $fixtureRoot -or $fixture.Parent.FullName -cne $buildDirectory.FullName -or
            ($fixture.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Refusing to remove unexpected fixture directory $($fixture.FullName)"
        }
        Remove-Item -LiteralPath $fixtureRoot -Recurse -Force
    }
}

Write-Output 'Development queue transition checks passed.'
