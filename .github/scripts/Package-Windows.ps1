[CmdletBinding()]
param(
    [ValidateSet('x64')]
    [string] $Target = 'x64',
    [ValidateSet('Debug', 'RelWithDebInfo', 'Release', 'MinSizeRel')]
    [string] $Configuration = 'RelWithDebInfo'
)

$ErrorActionPreference = 'Stop'

if ( $DebugPreference -eq 'Continue' ) {
    $VerbosePreference = 'Continue'
    $InformationPreference = 'Continue'
}

if ( $env:CI -eq $null ) {
    throw "Package-Windows.ps1 requires CI environment"
}

if ( ! ( [System.Environment]::Is64BitOperatingSystem ) ) {
    throw "Packaging script requires a 64-bit system to build and run."
}

if ( $PSVersionTable.PSVersion -lt '7.2.0' ) {
    Write-Warning 'The packaging script requires PowerShell Core 7. Install or upgrade your PowerShell version: https://aka.ms/pscore6'
    exit 2
}

function Package {
    trap {
        Write-Error $_
        exit 2
    }

    $ScriptHome = $PSScriptRoot
    $ProjectRoot = Resolve-Path -Path "$PSScriptRoot/../.."
    $BuildSpecFile = "${ProjectRoot}/buildspec.json"

    $UtilityFunctions = Get-ChildItem -Path $PSScriptRoot/utils.pwsh/*.ps1 -Recurse

    foreach( $Utility in $UtilityFunctions ) {
        Write-Debug "Loading $($Utility.FullName)"
        . $Utility.FullName
    }

    $BuildSpec = Get-Content -Path ${BuildSpecFile} -Raw | ConvertFrom-Json
    $ProductName = $BuildSpec.name
    $ProductVersion = $BuildSpec.version

    $OutputName = "${ProductName}-${ProductVersion}-windows-${Target}"

    $RemoveArgs = @{
        ErrorAction = 'SilentlyContinue'
        Path = @(
            "${ProjectRoot}/release/${ProductName}-*-windows-*.zip"
        )
    }

    Remove-Item @RemoveArgs

    Log-Group "Archiving ${ProductName}..."
    $CompressArgs = @{
        Path = (Get-ChildItem -Path "${ProjectRoot}/release/${Configuration}" -Exclude "${OutputName}*.*")
        CompressionLevel = 'Optimal'
        DestinationPath = "${ProjectRoot}/release/${OutputName}.zip"
        Verbose = ($Env:CI -ne $null)
    }
    Compress-Archive -Force @CompressArgs
    Log-Group

    Log-Group "Building Windows Installer (.exe) for ${ProductName}..."
    $IsccPath = "C:\Program Files (x86)\Inno Setup 6\ISCC.exe"
    if (-not (Test-Path $IsccPath)) {
        $IsccCmd = Get-Command iscc -ErrorAction SilentlyContinue
        if ($IsccCmd) {
            $IsccPath = $IsccCmd.Source
        } else {
            choco install innosetup -y --no-progress | Out-Null
            $IsccPath = "C:\Program Files (x86)\Inno Setup 6\ISCC.exe"
        }
    }

    $ReleaseDir = (Resolve-Path "${ProjectRoot}/release/${Configuration}").Path
    $OutDir = (Resolve-Path "${ProjectRoot}/release").Path
    $DisplayName = if ($BuildSpec.displayName) { $BuildSpec.displayName } else { $ProductName }
    $Author = if ($BuildSpec.author) { $BuildSpec.author } else { "xuanrancsh" }
    $Website = if ($BuildSpec.website) { $BuildSpec.website } else { "https://github.com/xuanrancsh/obs-multi-audio-monitor" }

    $IssContent = @"
[Setup]
AppName=$DisplayName
AppVersion=$ProductVersion
AppPublisher=$Author
AppPublisherURL=$Website
DefaultDirName={reg:HKLM\SOFTWARE\OBS Studio,|`"{autopf}\obs-studio`"}
DirExistsWarning=no
DisableProgramGroupPage=yes
OutputDir=$OutDir
OutputBaseFilename=$OutputName-Installer
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
WizardStyle=modern

[Files]
Source: "$ReleaseDir\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs; Excludes: "*.zip,*.exe,*.iss"
"@

    $IssPath = "${OutDir}\installer.iss"
    Set-Content -Path $IssPath -Value $IssContent -Encoding UTF8
    & $IsccPath $IssPath
    if ($LASTEXITCODE -ne 0) {
        throw "Inno Setup failed with exit code $LASTEXITCODE"
    }
    Log-Group
}

Package
