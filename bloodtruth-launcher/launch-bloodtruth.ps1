param(
    [string]$GamePath,
    [ValidateSet(0,30,60)][int]$MirrorFps=30,
    [ValidateSet('Original','Native','1.25x','High','1.75x','2.0x','2.25x','2.5x','Ultra8x','3.0x')][string]$Resolution='Native',
    [switch]$NoGui,
    [switch]$ValidateOnly,
    [switch]$OriginalMoveOrder
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
$settingsFile=Join-Path $PSScriptRoot 'launcher-settings.json'

$resPresets=@(
    [pscustomobject]@{ Key='Native';   Label='Native  - 960 x 1088 per eye (1.0x fixed, fastest)' },
    [pscustomobject]@{ Key='1.25x';    Label='1.25x   - 1200 x 1360 per eye (1.56x pixels)' },
    [pscustomobject]@{ Key='High';     Label='1.50x   - 1440 x 1632 per eye (2.25x pixels - Recommended)' },
    [pscustomobject]@{ Key='1.75x';    Label='1.75x   - 1680 x 1904 per eye (3.06x pixels)' },
    [pscustomobject]@{ Key='2.0x';     Label='2.00x   - 1920 x 2176 per eye (4.0x pixels)' },
    [pscustomobject]@{ Key='2.25x';    Label='2.25x   - 2160 x 2448 per eye (5.06x pixels)' },
    [pscustomobject]@{ Key='2.5x';     Label='2.50x   - 2400 x 2720 per eye (6.25x pixels)' },
    [pscustomobject]@{ Key='Ultra8x';  Label='2.83x   - 2715 x 3077 per eye (8.0x pixels - Heavy GPU)' },
    [pscustomobject]@{ Key='3.0x';     Label='3.00x   - 2880 x 3264 per eye (9.0x pixels - Very Heavy GPU)' },
    [pscustomobject]@{ Key='Original'; Label='Original - game-controlled adaptive resolution' }
)
$resKeys=@($resPresets | ForEach-Object { $_.Key })

if (-not $PSBoundParameters.ContainsKey('Resolution') -and -not $PSBoundParameters.ContainsKey('MirrorFps') -and (Test-Path -LiteralPath $settingsFile)) {
    try {
        $saved=Get-Content -LiteralPath $settingsFile -Raw | ConvertFrom-Json
        if ($saved.Resolution -and ($saved.Resolution -in $resKeys)) { $Resolution=$saved.Resolution }
        if ($null -ne $saved.MirrorFps -and ($saved.MirrorFps -in @(0,30,60))) { $MirrorFps=[int]$saved.MirrorFps }
        if (-not $PSBoundParameters.ContainsKey('OriginalMoveOrder') -and $null -ne $saved.OriginalMoveOrder) { $OriginalMoveOrder=[bool]$saved.OriginalMoveOrder }
        if (-not $GamePath -and $saved.GamePath -and (Test-Path -LiteralPath $saved.GamePath)) { $GamePath=$saved.GamePath }
    } catch { }
}
if (-not $GamePath) { $GamePath=Join-Path $root 'games/CUSA11108/files/uroot/eboot.bin' }

if (-not $NoGui -and -not $ValidateOnly) {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing
    [Windows.Forms.Application]::EnableVisualStyles()

    $form=New-Object Windows.Forms.Form
    $form.Text='Blood & Truth PC VR Launcher'
    $form.ClientSize=New-Object Drawing.Size(600,320)
    $form.FormBorderStyle='FixedDialog'
    $form.MaximizeBox=$false
    $form.StartPosition='CenterScreen'
    $form.Font=New-Object Drawing.Font('Segoe UI',9.5)

    $header=New-Object Windows.Forms.Label
    $header.Text='Blood & Truth (CUSA11108 v1.00) — PC VR OpenXR'
    $header.Font=New-Object Drawing.Font('Segoe UI',11,[Drawing.FontStyle]::Bold)
    $header.SetBounds(16,14,568,24)
    $form.Controls.Add($header)

    $sub=New-Object Windows.Forms.Label
    $sub.Text='Requires an active OpenXR runtime and two awake tracked controllers.'
    $sub.SetBounds(16,40,568,20)
    $form.Controls.Add($sub)

    $lblPath=New-Object Windows.Forms.Label
    $lblPath.Text='Game eboot.bin:'
    $lblPath.SetBounds(16,70,140,20)
    $form.Controls.Add($lblPath)

    $pathBox=New-Object Windows.Forms.TextBox
    $pathBox.Text=$GamePath
    $pathBox.SetBounds(16,92,482,25)
    $form.Controls.Add($pathBox)

    $browse=New-Object Windows.Forms.Button
    $browse.Text='Browse...'
    $browse.SetBounds(504,91,80,27)
    $browse.Add_Click({
        $dlg=New-Object Windows.Forms.OpenFileDialog
        $dlg.Filter='PS4 Executable (eboot.bin)|eboot.bin|All files (*.*)|*.*'
        if (Test-Path -LiteralPath $pathBox.Text) { $dlg.InitialDirectory=Split-Path $pathBox.Text -Parent }
        if ($dlg.ShowDialog() -eq 'OK') { $pathBox.Text=$dlg.FileName }
        $dlg.Dispose()
    })
    $form.Controls.Add($browse)

    $lblRes=New-Object Windows.Forms.Label
    $lblRes.Text='Stereo Render Resolution (per eye):'
    $lblRes.SetBounds(16,128,320,20)
    $form.Controls.Add($lblRes)

    $resolutionBox=New-Object Windows.Forms.ComboBox
    $resolutionBox.DropDownStyle='DropDownList'
    $resolutionBox.SetBounds(16,150,568,26)
    foreach ($p in $resPresets) { [void]$resolutionBox.Items.Add($p.Label) }
    $selIdx=[array]::IndexOf($resKeys,$Resolution)
    $resolutionBox.SelectedIndex=if ($selIdx -ge 0) { $selIdx } else { 0 }
    $form.Controls.Add($resolutionBox)

    $lblMirror=New-Object Windows.Forms.Label
    $lblMirror.Text='Desktop Mirror Cap (headset rate is independent):'
    $lblMirror.SetBounds(16,188,360,20)
    $form.Controls.Add($lblMirror)

    $mirror=New-Object Windows.Forms.ComboBox
    $mirror.DropDownStyle='DropDownList'
    $mirror.SetBounds(16,210,280,26)
    [void]$mirror.Items.Add('Desktop mirror: 30 FPS')
    [void]$mirror.Items.Add('Desktop mirror: 60 FPS')
    [void]$mirror.Items.Add('Desktop mirror: uncapped')
    $mirror.SelectedIndex=[array]::IndexOf(@(30,60,0),$MirrorFps)
    $form.Controls.Add($mirror)

    $swapCheck=New-Object Windows.Forms.CheckBox
    $swapCheck.Text='Use original (unswapped) Move hand order'
    $swapCheck.Checked=[bool]$OriginalMoveOrder
    $swapCheck.SetBounds(315,212,270,24)
    $form.Controls.Add($swapCheck)

    $cancel=New-Object Windows.Forms.Button
    $cancel.Text='Cancel'
    $cancel.SetBounds(300,266,95,34)
    $cancel.DialogResult='Cancel'
    $form.Controls.Add($cancel)
    $form.CancelButton=$cancel

    $play=New-Object Windows.Forms.Button
    $play.Text='Start Blood & Truth'
    $play.SetBounds(404,266,180,34)
    $play.DialogResult='OK'
    $form.Controls.Add($play)
    $form.AcceptButton=$play

    if ($form.ShowDialog() -ne 'OK') { $form.Dispose(); return }
    $GamePath=$pathBox.Text
    $MirrorFps=@(30,60,0)[$mirror.SelectedIndex]
    $Resolution=$resKeys[$resolutionBox.SelectedIndex]
    $OriginalMoveOrder=[bool]$swapCheck.Checked
    $form.Dispose()

    try {
        [ordered]@{
            GamePath=$GamePath
            Resolution=$Resolution
            MirrorFps=$MirrorFps
            OriginalMoveOrder=[bool]$OriginalMoveOrder
        } | ConvertTo-Json | Set-Content -LiteralPath $settingsFile -Encoding UTF8
    } catch { }
}

if (-not (Test-Path -LiteralPath $GamePath)) { throw 'The complete extracted CUSA11108 game is required at games/CUSA11108/files/uroot.' }
if ((Get-FileHash -LiteralPath $GamePath).Hash -ne '9312B61DAF0AC023F66203F59BC3563497C26BF6E97199833B9B60CEF14B65F7') { throw 'This prototype requires Blood & Truth CUSA11108 version 1.00.' }
if (-not (Test-Path -LiteralPath (Join-Path (Split-Path $GamePath -Parent) 'sce_sys/param.sfo'))) { throw 'The game metadata is missing.' }
New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot 'user/log') -Force | Out-Null
foreach ($name in @('config','users')) {
    $destination=Join-Path $PSScriptRoot ('user/'+$name+'.json')
    if (-not (Test-Path -LiteralPath $destination)) { Copy-Item -LiteralPath (Join-Path $PSScriptRoot ($name+'-default.json')) -Destination $destination }
}
# Ensure high-resolution presets have enough PS4 direct memory (avoids OOM crash at 2.0x-3.0x) and async logging.
try {
    $cfgFile=Join-Path $PSScriptRoot 'user/config.json'
    $cfg=Get-Content -LiteralPath $cfgFile -Raw | ConvertFrom-Json
    $dirty=$false
    if ($null -eq $cfg.General.extra_dmem_in_mbytes -or [int]$cfg.General.extra_dmem_in_mbytes -lt 4096) {
        $cfg.General.extra_dmem_in_mbytes=4096
        $dirty=$true
    }
    if ($null -ne $cfg.Log -and $cfg.Log.sync -eq $true) {
        $cfg.Log.sync=$false
        $dirty=$true
    }
    if ($dirty) { $cfg | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $cfgFile -Encoding UTF8 }
} catch { }
$exe=Join-Path $PSScriptRoot 'shadps4.exe'
if (-not (Test-Path $exe)) { throw 'Emulator executable is missing.' }
$resolutionHelper=Join-Path $PSScriptRoot 'set-native-resolution.ps1'
if ($Resolution -ne 'Original' -and -not (Test-Path -LiteralPath $resolutionHelper)) { throw 'Native resolution helper is missing.' }
if ($ValidateOnly) { [pscustomobject]@{GamePath=$GamePath;Executable=$exe;MirrorFps=$MirrorFps;Resolution=$Resolution}; return }
if (Get-Process shadps4 -ErrorAction SilentlyContinue) { throw 'Close the running emulator first.' }

$env:SHADPS4_OPENXR='1'; $env:SHADPS4_VR='1'
if (-not $env:SHADPS4_BLOODTRUTH_DMEM_ALIAS) { $env:SHADPS4_BLOODTRUTH_DMEM_ALIAS='1' }
$env:SHADPS4_XR_WAIT='0'; $env:SHADPS4_XR_PAUSE='0'
$env:SHADPS4_XR_GAMEPAD_LAYOUT='1'
$env:SHADPS4_MOVE_SWAP_HANDS=if ($OriginalMoveOrder) { '0' } else { '1' }
$env:SHADPS4_VR_WINDOW_FPS=[string]$MirrorFps
$env:SHADPS4_TITLE_RESOLUTION='title'; $env:SHADPS4_TITLE_EYE_WIDTH=''
$env:SHADPS4_VR_FPS_CAP=''; $env:SHADPS4_VR_PACE='1'
$env:SHADPS4_INPUT_SCRIPT=''; $env:SHADPS4_LIVE_INPUT=''
$env:SHADPS4_XR_TEST_PRESS=''; $env:SHADPS4_XR_TEST_TURN=''

$process=Start-Process -FilePath $exe -WorkingDirectory $PSScriptRoot -ArgumentList @('-g',('"'+$GamePath+'"')) -WindowStyle Hidden -PassThru
if ($Resolution -ne 'Original') {
    $shell=Join-Path $PSHOME 'powershell.exe'
    if (-not (Test-Path -LiteralPath $shell)) { $shell=Join-Path $PSHOME 'pwsh.exe' }
    $resolutionProcess=Start-Process -FilePath $shell -ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-File',('"'+$resolutionHelper+'"'),'-GameProcessId',$process.Id,'-Resolution',$Resolution,'-InstallPath',('"'+$PSScriptRoot+'"')) -WindowStyle Hidden -PassThru
}
Write-Host "Blood & Truth started ($Resolution). Log: $PSScriptRoot\user\log\shad_log.txt"
$process.WaitForExit()
if ($process.ExitCode -ne 0) { throw "Blood & Truth ended with code $($process.ExitCode). See user\log\shad_log.txt." }
