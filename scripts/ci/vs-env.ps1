# Loads the x64 environment of the newest Visual Studio with the C++ tools into this PowerShell session and, under
# GitHub Actions, into the later steps of the job.
$installer = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
$vs = & "$installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath
if (-not $vs) {
    throw 'no Visual Studio with the x64 C++ tools was found'
}
# vcvars64.bat runs vswhere too.
$env:PATH = "$installer;$env:PATH"
foreach ($line in cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set") {
    $name, $value = $line -split '=', 2
    if ($value -cne [Environment]::GetEnvironmentVariable($name)) {
        Set-Item "env:$name" $value
        if ($env:GITHUB_ENV) {
            Add-Content $env:GITHUB_ENV "$name=$value"
        }
    }
}
