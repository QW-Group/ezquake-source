function Show-MessageBox {
    param ([string]$message)
    Add-Type -AssemblyName PresentationFramework
    [System.Windows.MessageBox]::Show($message, "Bootstrap Error", 'OK', 'Warning')
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    Show-MessageBox "Git is needed to checkout vcpkg, but it's not installed or not available in PATH."
    exit 1
}

if (Test-Path ".git") {
    git submodule update --init --recursive
}

if (-not (Test-Path "vcpkg/.git")) {
    if (-not (Test-Path "version.json")) {
        Show-MessageBox "Unable to checkout correct version of vcpkg without 'version.json'."
        exit 1
    }

    try {
        $versionData = Get-Content -Raw -Path "version.json" | ConvertFrom-Json
    } catch {
        Show-MessageBox "version.json is not valid JSON."
        exit 1
    }

    $vcpkgVersion = $versionData.vcpkg
    if (-not $vcpkgVersion) {
        Show-MessageBox "Could not extract vcpkg version from version.json."
        exit 1
    }

    if (Test-Path "vcpkg") {
        Remove-Item -Recurse -Force "vcpkg"
    }

    # Release archives can pin a commit between vcpkg tags.
    git init -q vcpkg
    if ($LASTEXITCODE -eq 0) { git -C vcpkg remote add origin https://github.com/microsoft/vcpkg.git }
    if ($LASTEXITCODE -eq 0) { git -C vcpkg fetch --depth 1 origin $vcpkgVersion }
    if ($LASTEXITCODE -eq 0) { git -C vcpkg checkout --detach FETCH_HEAD }
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -Recurse -Force "vcpkg" -ErrorAction SilentlyContinue
        Show-MessageBox "Checkout of vcpkg failed."
        exit 1
    }
}

& "vcpkg/bootstrap-vcpkg.bat" -disableMetrics