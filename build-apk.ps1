param(
    [string]$AndroidSdk = $env:ANDROID_HOME,
    [string]$JavaHome = $env:JAVA_HOME,
    [string]$KotlinLib,
    [string]$FirmwareBundles
)

$ErrorActionPreference = 'Stop'
$bundleFiles = @()
if ($PSBoundParameters.ContainsKey('FirmwareBundles')) {
    if (-not $FirmwareBundles -or -not (Test-Path -LiteralPath $FirmwareBundles -PathType Container)) {
        throw "Missing FirmwareBundles directory: $FirmwareBundles"
    }
    $bundleFiles = @('manifest.json')
    $bundleManifest = Get-Content -LiteralPath (Join-Path $FirmwareBundles 'manifest.json') -Encoding UTF8 -Raw | ConvertFrom-Json
    foreach ($profile in $bundleManifest.profiles) {
        foreach ($entry in $profile.files) {
            $relative = $entry.path
            if ($relative -isnot [string] -or $relative -cnotmatch '\A(c3-4g-ble|c3-bleonly|s3-bleonly)/(bootloader|partition-table|ota_data_initial|app)\.bin\z' -or
                $Matches[1] -cne $profile.id -or $relative -in $bundleFiles) {
                throw "Invalid firmware path: $relative"
            }
            $file = Get-Item -LiteralPath (Join-Path $FirmwareBundles $relative)
            if (($file.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                ($file.Directory.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                $file.Length -ne $entry.size -or (Get-FileHash -LiteralPath $file.FullName).Hash -ne $entry.sha256) {
                throw "Invalid firmware file: $relative"
            }
            $bundleFiles += $relative
        }
    }
    if ($bundleFiles.Count -ne 13) { throw 'Expected three standard four-image profiles.' }
}
if (-not $AndroidSdk) { $AndroidSdk = Join-Path $env:LOCALAPPDATA 'Android\Sdk' }
if (-not $JavaHome) { throw 'Set JAVA_HOME to a JDK 17 or newer, or pass -JavaHome.' }

$sdk = (Resolve-Path -LiteralPath $AndroidSdk).Path
$jdk = (Resolve-Path -LiteralPath $JavaHome).Path
$tools = Join-Path $sdk 'build-tools\36.1.0'
$android = Join-Path $sdk 'platforms\android-36\android.jar'
$source = Join-Path $PSScriptRoot 'app\src\main'
$build = Join-Path $PSScriptRoot 'app\build'
$output = Join-Path $build 'outputs\apk\debug'
$work = Join-Path $build ('sdk-' + [guid]::NewGuid().ToString('N'))
$generated = Join-Path $work 'generated'
$classes = Join-Path $work 'classes'
$key = Join-Path $build 'vehicle-debug.keystore'
$apk = Join-Path $output 'vehicle-control.apk'
if (-not $KotlinLib) {
    $compilerJar = Get-ChildItem -LiteralPath (Join-Path $env:USERPROFILE '.gradle\wrapper\dists') -Recurse -Filter 'kotlin-compiler-embeddable-2.0.21.jar' |
        Select-Object -First 1
    if (-not $compilerJar) { throw 'Pass -KotlinLib with the Kotlin 2.0.21 compiler and runtime jars.' }
    $KotlinLib = $compilerJar.DirectoryName
}
$stdlib = Join-Path $KotlinLib 'kotlin-stdlib-2.0.21.jar'

function Invoke-AndroidTool {
    param([string]$Program, [string[]]$Arguments)
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program exited with code $LASTEXITCODE" }
}

foreach ($path in @($android, (Join-Path $tools 'aapt2.exe'), (Join-Path $tools 'lib\d8.jar'),
        (Join-Path $tools 'lib\apksigner.jar'), (Join-Path $jdk 'bin\javac.exe'))) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing dependency $path" }
}

New-Item -ItemType Directory -Path @($generated, $classes, $output) -Force | Out-Null
try {
    $manifest = Join-Path $work 'AndroidManifest.xml'
    $sourceManifest = Get-Content -LiteralPath (Join-Path $source 'AndroidManifest.xml') -Raw -Encoding utf8
    $sourceManifest.Replace('<manifest ', '<manifest package="com.qcby.vehiclecontrol" ') |
        Set-Content -LiteralPath $manifest -Encoding utf8

    $resources = Join-Path $work 'resources.zip'
    $unsigned = Join-Path $work 'unsigned.apk'
    $aapt = Join-Path $tools 'aapt2.exe'
    Invoke-AndroidTool $aapt @('compile', '--dir', (Join-Path $source 'res'), '-o', $resources)
    Invoke-AndroidTool $aapt @('link', '-o', $unsigned, '-I', $android, '--manifest', $manifest,
        '--java', $generated, '--min-sdk-version', '26', '--target-sdk-version', '36',
        '--version-code', '31', '--version-name', '2.4.3',
        '-R', $resources, '--auto-add-overlay')

    $sources = Get-ChildItem -LiteralPath @((Join-Path $source 'java'), $generated) -Filter '*.java' -File -Recurse |
        Select-Object -ExpandProperty FullName
    $compiler = Join-Path $jdk 'bin\javac.exe'
    $compilePlatform = Join-Path $work 'android.jar'
    Copy-Item -LiteralPath $android -Destination $compilePlatform
    $kotlinSources = Get-ChildItem -LiteralPath (Join-Path $source 'java') -Filter '*.kt' -File -Recurse |
        Select-Object -ExpandProperty FullName
    $java = Join-Path $jdk 'bin\java.exe'
    Invoke-AndroidTool $java (@('-cp', (Join-Path $KotlinLib '*'), 'org.jetbrains.kotlin.cli.jvm.K2JVMCompiler',
        '-no-stdlib', '-no-reflect', '-jvm-target', '17', '-classpath', ($compilePlatform + ';' + $stdlib),
        '-d', $classes) + $kotlinSources + $sources)
    Invoke-AndroidTool $compiler (@('--release', '17', '-encoding', 'UTF-8', '-cp', ($compilePlatform + ';' + $classes + ';' + $stdlib),
        '-d', $classes) + $sources)
    $classJar = Join-Path $work 'classes.jar'
    Invoke-AndroidTool (Join-Path $jdk 'bin\jar.exe') @('--create', '--file', $classJar, '-C', $classes, '.')
    $java = Join-Path $jdk 'bin\java.exe'
    Invoke-AndroidTool $java @('-cp', (Join-Path $tools 'lib\d8.jar'), 'com.android.tools.r8.D8',
        '--lib', $android, '--min-api', '26', '--output', $work, $classJar, $stdlib)

    $jarExe = Join-Path $jdk 'bin\jar.exe'
    Invoke-AndroidTool $jarExe @('uf0', $unsigned, '-C', $work, 'classes.dex')
    $assetsRoot = Join-Path $source 'assets'
    if (Test-Path -LiteralPath $assetsRoot -PathType Container) {
        $assetStage = Join-Path $work 'assetstage'
        New-Item -ItemType Directory -Path (Join-Path $assetStage 'assets') -Force | Out-Null
        Get-ChildItem -LiteralPath $assetsRoot | Where-Object { $_.Name -ne 'firmware-bundles' } |
            Copy-Item -Destination (Join-Path $assetStage 'assets') -Recurse -Exclude 'bydseed.bin' -Force
        foreach ($relative in $bundleFiles) {
            $dest = Join-Path $assetStage "assets/firmware-bundles/$relative"
            New-Item -ItemType Directory -Path (Split-Path -Parent $dest) -Force | Out-Null
            Copy-Item -LiteralPath (Join-Path $FirmwareBundles $relative) -Destination $dest
        }
        Invoke-AndroidTool $jarExe @('uf', $unsigned, '-C', $assetStage, 'assets')
    }
    $jniRoot = Join-Path $source 'jniLibs'
    if (Test-Path -LiteralPath $jniRoot -PathType Container) {
        $libStage = Join-Path $work 'libstage'
        New-Item -ItemType Directory -Path (Join-Path $libStage 'lib') -Force | Out-Null
        Copy-Item -Path (Join-Path $jniRoot '*') -Destination (Join-Path $libStage 'lib') -Recurse -Force
        Invoke-AndroidTool $jarExe @('uf0', $unsigned, '-C', $libStage, 'lib')
    }
    $aligned = Join-Path $work 'aligned.apk'
    Invoke-AndroidTool (Join-Path $tools 'zipalign.exe') @('-f', '-P', '16', '4', $unsigned, $aligned)
    if (-not (Test-Path -LiteralPath $key -PathType Leaf)) {
        Invoke-AndroidTool (Join-Path $jdk 'bin\keytool.exe') @('-genkeypair', '-noprompt',
            '-keystore', $key, '-storepass', 'android', '-keypass', 'android', '-alias', 'androiddebugkey',
            '-keyalg', 'RSA', '-keysize', '2048', '-validity', '10000', '-dname', 'CN=Android Debug,O=Android,C=US')
    }
    $signer = Join-Path $tools 'lib\apksigner.jar'
    $signed = Join-Path $work 'vehicle-control.apk'
    Invoke-AndroidTool $java @('-jar', $signer, 'sign', '--ks', $key, '--ks-key-alias', 'androiddebugkey',
        '--ks-pass', 'pass:android', '--key-pass', 'pass:android',
        '--v2-signing-enabled', 'true', '--v3-signing-enabled', 'true', '--v4-signing-enabled', 'false',
        '--out', $signed, $aligned)
    Invoke-AndroidTool $java @('-jar', $signer, 'verify', '--verbose', $signed)
    Copy-Item -LiteralPath $signed -Destination $apk -Force
    Write-Output $apk
} finally {
    $resolvedWork = (Resolve-Path -LiteralPath $work).Path
    $resolvedBuild = (Resolve-Path -LiteralPath $build).Path
    if ((Split-Path -Parent $resolvedWork) -eq $resolvedBuild -and
            (Split-Path -Leaf $resolvedWork) -match '^sdk-[a-f0-9]{32}$') {
        Remove-Item -LiteralPath $resolvedWork -Recurse
    }
}
