param(
    [string]$RepoRoot    = (Split-Path -Parent $PSScriptRoot),
    [string]$OutDir      = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\dist"),
    [string]$BuildBinDir = "",
    [string]$Version     = "",
    [string]$CommitRef   = "HEAD",
    [switch]$AllowDirty,
    [switch]$SkipBinaries
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName Microsoft.VisualBasic

$RepoRoot = [System.IO.Path]::GetFullPath($RepoRoot)
$OutDir   = [System.IO.Path]::GetFullPath($OutDir)

if (-not (Test-Path -LiteralPath $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}

$gitExe = "git"
if (Test-Path "D:\DevTools\Tools\Git\cmd\git.exe") {
    $gitExe = "D:\DevTools\Tools\Git\cmd\git.exe"
}

$commitSha = ((& $gitExe -C $RepoRoot rev-parse "$CommitRef^{commit}") | Select-Object -First 1)
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($commitSha)) {
    throw "PACKAGE_GIT_REF_INVALID: no se pudo resolver '$CommitRef' en $RepoRoot"
}
$commitSha = $commitSha.Trim()

$cmake = (& $gitExe -C $RepoRoot show "${commitSha}:CMakeLists.txt") -join "`n"
if ($LASTEXITCODE -ne 0 -or $cmake -notmatch '(?im)^\s*project\(Migratool\s+VERSION\s+(\d+\.\d+\.\d+)\b') {
    throw "PACKAGE_VERSION_UNAVAILABLE: el commit '$commitSha' no declara una versión de Migratool en CMake."
}
$commitVersion = $Matches[1]
if ($Version -and $Version -ne $commitVersion) {
    throw "PACKAGE_BLOCKED_VERSION_MISMATCH: se solicitó '$Version' y el commit declara '$commitVersion'."
}
$Version = $commitVersion

$treeSha = ((& $gitExe -C $RepoRoot rev-parse "$CommitRef^{tree}") | Select-Object -First 1)
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($treeSha)) {
    throw "PACKAGE_GIT_TREE_INVALID: no se pudo resolver árbol de '$CommitRef'"
}
$treeSha = $treeSha.Trim()

$dirtyOut = & $gitExe -C $RepoRoot status --porcelain
if ($LASTEXITCODE -ne 0) {
    throw "PACKAGE_GIT_STATUS_FAILED en $RepoRoot"
}
$workingTreeClean = [string]::IsNullOrWhiteSpace(($dirtyOut -join "`n"))
if (-not $AllowDirty -and -not $workingTreeClean) {
    throw "PACKAGE_BLOCKED_DIRTY_TREE: el repositorio tiene cambios sin commit. Haga commit primero o pase -AllowDirty explícitamente."
}

$appFiles = @(
    "migratool-cli.exe",
    "migratool-cli-0.3.exe",
    "Migratool.exe",
    "Migratool-0.3.exe"
)
$verifiedBinaries = $null
$binZipPath = Join-Path $OutDir "Migratool-$Version-win-x64.zip"
$receipt = $null
$appHashes = @{}

if (-not $SkipBinaries) {
    if ([string]::IsNullOrWhiteSpace($BuildBinDir)) {
        $BuildBinDir = Join-Path $RepoRoot "build\delivery\bin"
    }
    $BuildBinDir = [System.IO.Path]::GetFullPath($BuildBinDir)
    $requiredFiles = $appFiles + @(
        "build-receipt.json",
        "sqlite3.dll",
        "adapters\roslyn\RoslynAdapter.dll"
    )
    foreach ($rel in $requiredFiles) {
        $srcPath = Join-Path $BuildBinDir $rel
        if (-not (Test-Path -LiteralPath $srcPath -PathType Leaf)) {
            throw "PACKAGE_BLOCKED_MISSING_BUILD: falta artefacto requerido '$srcPath'."
        }
    }

    $receipt = Get-Content -LiteralPath (Join-Path $BuildBinDir "build-receipt.json") -Raw | ConvertFrom-Json
    $receiptCleanOk = $AllowDirty -or ($receipt.working_tree_clean -eq $true)
    if ($receipt.schema -ne "migratool.build-receipt/1" -or $receipt.configuration -ne "Release" -or
        -not $receiptCleanOk -or $receipt.git_commit_sha -notmatch '^[0-9a-f]{40}$' -or
        $receipt.source_sha256 -notmatch '^[0-9a-f]{64}$' -or $receipt.version -notmatch '^\d+\.\d+\.\d+$') {
        throw "PACKAGE_BLOCKED_BUILD_RECEIPT: se requiere el recibo de una compilación Release válida."
    }
    if ($receipt.git_commit_sha -ne $commitSha) {
        throw "PACKAGE_BLOCKED_BUILD_COMMIT: el recibo identifica '$($receipt.git_commit_sha)' y el commit solicitado es '$commitSha'."
    }
    if ($receipt.version -ne $Version) {
        throw "PACKAGE_BLOCKED_VERSION_MISMATCH: el recibo declara versión '$($receipt.version)' y el commit '$Version'."
    }

    foreach ($rel in $appFiles) {
        $path = Join-Path $BuildBinDir $rel
        $prop = $receipt.artifacts.PSObject.Properties[$rel]
        $expected = if ($prop) { [string]$prop.Value } else { "" }
        $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($expected -notmatch '^[0-9a-f]{64}$' -or $actual -ne $expected) {
            throw "PACKAGE_BLOCKED_BINARY_HASH: $rel no coincide con el recibo de compilación."
        }
        $metadata = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($path)
        if ($metadata.FileVersion -ne $Version -or $metadata.ProductVersion -ne $Version) {
            throw "PACKAGE_BLOCKED_PE_VERSION: $rel declara FileVersion='$($metadata.FileVersion)' ProductVersion='$($metadata.ProductVersion)' en lugar de '$Version'."
        }
        $appHashes[$rel] = $actual
    }
    foreach ($base in @("migratool-cli", "Migratool")) {
        if ($appHashes["$base.exe"] -ne $appHashes["$base-0.3.exe"]) {
            throw "PACKAGE_BLOCKED_ALIAS_HASH: $base.exe y $base-0.3.exe tienen huellas distintas."
        }
    }

    $identity = & (Join-Path $BuildBinDir "migratool-cli.exe") --version | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0 -or $identity.version -ne $Version -or $identity.build.version -ne $Version -or
        $identity.build.git_commit -ne $commitSha -or $identity.build.build_id -ne $receipt.build_id -or
        $identity.build.source_sha256 -ne $receipt.source_sha256 -or
        $identity.build.binary_sha256 -ne $appHashes["migratool-cli.exe"]) {
        throw "PACKAGE_BLOCKED_BUILD_IDENTITY: el CLI y el recibo identifican compilaciones distintas."
    }
}

$srcZipPath  = Join-Path $OutDir "Migratool-$Version-src-clean.zip"
$evidZipPath = Join-Path $OutDir "Migratool-$Version-evidence.zip"

$zipsToClean = @($srcZipPath, $evidZipPath)
if (-not $SkipBinaries) { $zipsToClean += $binZipPath }
foreach ($oldZip in $zipsToClean) {
    if (Test-Path -LiteralPath $oldZip -PathType Leaf) {
        [Microsoft.VisualBasic.FileIO.FileSystem]::DeleteFile($oldZip, 'OnlyErrorDialogs', 'SendToRecycleBin')
    }
}

# Empaquetado inmutable directo desde el objeto commit de Git (jamás lee archivos modificados del working tree)
& $gitExe -C $RepoRoot archive --format=zip --output=$srcZipPath $commitSha
if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $srcZipPath -PathType Leaf)) {
    throw "PACKAGE_GIT_ARCHIVE_FAILED para commit $commitSha"
}

$srcEntries = 0
$srcInspect = [System.IO.Compression.ZipFile]::OpenRead($srcZipPath)
try {
    $srcEntries = ($srcInspect.Entries | Where-Object { -not $_.FullName.EndsWith("/") }).Count
} finally {
    $srcInspect.Dispose()
}

$binaryPackageObj = $null
if (-not $SkipBinaries) {
    $binZip = [System.IO.Compression.ZipFile]::Open($binZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    $binEntries = 0
    try {
        $toInclude = $appFiles + @("build-receipt.json", "sqlite3.dll")
        $optionalRuntimeDlls = @(
            "libclang.dll", "libzip.dll", "zip.dll",
            "zlib1.dll", "bz2.dll", "zstd.dll", "lzma.dll",
            "libbz2-1.dll", "libzstd.dll", "liblzma-5.dll"
        )
        foreach ($optDll in $optionalRuntimeDlls) {
            if (Test-Path -LiteralPath (Join-Path $BuildBinDir $optDll) -PathType Leaf) {
                $toInclude += $optDll
            }
        }
        foreach ($rel in $toInclude) {
            $full = Join-Path $BuildBinDir $rel
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $binZip, $full, $rel.Replace('\', '/'), [System.IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
            $binEntries++
        }
        $roslynDir = Join-Path $BuildBinDir "adapters\roslyn"
        Get-ChildItem -LiteralPath $roslynDir -Recurse -File | Sort-Object FullName | ForEach-Object {
            $relEntry = $_.FullName.Substring($BuildBinDir.Length).TrimStart('\', '/').Replace('\', '/')
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $binZip, $_.FullName, $relEntry, [System.IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
            $binEntries++
        }
    } finally {
        $binZip.Dispose()
    }
    $binInfo = Get-Item -LiteralPath $binZipPath
    $verifiedBinaries = [ordered]@{
        build_id       = $receipt.build_id
        source_sha256  = $receipt.source_sha256
        git_commit_sha = $receipt.git_commit_sha
        hashes         = [ordered]@{
            "migratool-cli.exe"     = $appHashes["migratool-cli.exe"]
            "migratool-cli-0.3.exe" = $appHashes["migratool-cli-0.3.exe"]
            "Migratool.exe"         = $appHashes["Migratool.exe"]
            "Migratool-0.3.exe"     = $appHashes["Migratool-0.3.exe"]
        }
    }
    $binaryPackageObj = [ordered]@{
        path          = $binZipPath
        size_bytes    = $binInfo.Length
        size_kb       = [math]::Round($binInfo.Length / 1024.0, 2)
        entries_count = $binEntries
        sha256        = (Get-FileHash -LiteralPath $binZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}

$evidZip = [System.IO.Compression.ZipFile]::Open($evidZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
$evidEntries = 0
try {
    $lastTestCand = if (-not [string]::IsNullOrWhiteSpace($BuildBinDir)) {
        Join-Path (Split-Path -Parent $BuildBinDir) "Testing\Temporary\LastTest.log"
    } else {
        Join-Path $RepoRoot "build\delivery\Testing\Temporary\LastTest.log"
    }
    $evidenceFiles = @(
        @{ Path = (Join-Path $RepoRoot "build\migratool-1.0-benchmark.json"); Entry = "benchmarks/migratool-1.0-benchmark.json" },
        @{ Path = (Join-Path $RepoRoot "build\migratool-2.0-competitor-benchmark.json"); Entry = "benchmarks/migratool-2.0-competitor-benchmark.json" },
        @{ Path = (Join-Path $RepoRoot "build\migratool-1.0-competitor-benchmark.json"); Entry = "benchmarks/migratool-1.0-competitor-benchmark.json" },
        @{ Path = $lastTestCand; Entry = "ctest/LastTest.log" },
        @{ Path = (Join-Path $RepoRoot "release\stable\bin\stable-manifest.json"); Entry = "release/stable-manifest.json" },
        @{ Path = (Join-Path $RepoRoot "CHANGELOG.md"); Entry = "docs/CHANGELOG.md" }
    )
    if (-not $SkipBinaries) {
        $evidenceFiles += @{ Path = (Join-Path $BuildBinDir "build-receipt.json"); Entry = "build/build-receipt.json" }
    }
    foreach ($item in $evidenceFiles) {
        if (Test-Path -LiteralPath $item.Path -PathType Leaf) {
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $evidZip,
                $item.Path,
                $item.Entry,
                [System.IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
            $evidEntries++
        }
    }
} finally {
    $evidZip.Dispose()
}

$srcInfo  = Get-Item -LiteralPath $srcZipPath
$evidInfo = Get-Item -LiteralPath $evidZipPath

$manifest = [ordered]@{
    schema             = "migratool.release-package/3"
    version            = $Version
    git_commit_sha     = $commitSha
    git_tree_sha       = $treeSha
    working_tree_clean = $workingTreeClean
    generated_at_utc   = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    source_package     = [ordered]@{
        path             = $srcZipPath
        size_bytes       = $srcInfo.Length
        size_kb          = [math]::Round($srcInfo.Length / 1024.0, 2)
        entries_count    = $srcEntries
        sha256           = (Get-FileHash -LiteralPath $srcZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
        source_selection = "git archive $commitSha (immutable Git object)"
    }
    evidence_package   = [ordered]@{
        path          = $evidZipPath
        size_bytes    = $evidInfo.Length
        size_kb       = [math]::Round($evidInfo.Length / 1024.0, 2)
        entries_count = $evidEntries
        sha256        = (Get-FileHash -LiteralPath $evidZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}
if ($binaryPackageObj -ne $null) {
    $manifest["binary_package"] = $binaryPackageObj
    $manifest["verified_binaries"] = $verifiedBinaries
}

$manifestPath = Join-Path $OutDir "package-manifest.json"
$manifest | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
Write-Output ($manifest | ConvertTo-Json -Depth 6)
