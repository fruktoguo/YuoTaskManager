param([ValidateSet('Release','Debug')][string]$Configuration = 'Release', [switch]$Test, [switch]$Install)
$ErrorActionPreference = 'Stop'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Install Visual Studio 2022 Desktop development with C++ and the Windows 11 SDK.' }
$msbuild = Join-Path $vs 'MSBuild\Current\Bin\MSBuild.exe'
& $msbuild (Join-Path $PSScriptRoot 'YuoTaskManager.vcxproj') /nologo /m /v:minimal /p:Platform=x64 /p:Configuration=$Configuration
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$app = Join-Path $PSScriptRoot "bin\$Configuration\YuoTaskManager.exe"
if ($Test) {
    $info = New-Object Diagnostics.ProcessStartInfo $app, '--self-test'
    $info.UseShellExecute = $false
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $result = [Diagnostics.Process]::Start($info)
    $output = $result.StandardOutput.ReadToEndAsync()
    $errors = $result.StandardError.ReadToEndAsync()
    if (-not $result.WaitForExit(60000)) { $result.Kill(); throw 'Self-test timed out.' }
    Write-Output $output.Result
    if ($errors.Result) { [Console]::Error.WriteLine($errors.Result) }
    if ($result.ExitCode -ne 0) { exit $result.ExitCode }
}
if ($Install) {
    $inst = Start-Process -FilePath $app -ArgumentList '--install-quiet' -Wait -PassThru
    exit $inst.ExitCode
}
