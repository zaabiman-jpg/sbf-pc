# Sega Bass Fishing PC port - setup window. Started by Setup.cmd.
# Runs setup\sbf_setup.py with the bundled Python and shows its progress.
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$root   = Split-Path -Parent $PSScriptRoot
$python = Join-Path $root 'tools\python\python.exe'
$script = Join-Path $root 'setup\sbf_setup.py'

$form = New-Object Windows.Forms.Form
$form.Text = 'Sega Bass Fishing - PC setup'
$form.ClientSize = New-Object Drawing.Size 620, 430
$form.FormBorderStyle = 'FixedDialog'; $form.MaximizeBox = $false
$form.StartPosition = 'CenterScreen'
$font = New-Object Drawing.Font 'Segoe UI', 10

function Add-Ctl($ctl, $x, $y, $w, $h) { $ctl.Location = New-Object Drawing.Point $x, $y; $ctl.Size = New-Object Drawing.Size $w, $h; $ctl.Font = $font; $form.Controls.Add($ctl); $ctl }

$intro = Add-Ctl (New-Object Windows.Forms.Label) 15 10 590 44
$intro.Text = "This builds the game from your own disc image of Sega Bass Fishing (USA). Pick the disc's .cue or .gdi file and a folder for the game, then press Build."

$l1 = Add-Ctl (New-Object Windows.Forms.Label) 15 62 120 22; $l1.Text = 'Disc image:'
$disc = Add-Ctl (New-Object Windows.Forms.TextBox) 135 60 380 24
$b1 = Add-Ctl (New-Object Windows.Forms.Button) 522 59 85 27; $b1.Text = 'Browse...'
$l2 = Add-Ctl (New-Object Windows.Forms.Label) 15 96 120 22; $l2.Text = 'Install to:'
$out = Add-Ctl (New-Object Windows.Forms.TextBox) 135 94 380 24
$out.Text = Join-Path $root 'Sega Bass Fishing'
$b2 = Add-Ctl (New-Object Windows.Forms.Button) 522 93 85 27; $b2.Text = 'Browse...'

$go = Add-Ctl (New-Object Windows.Forms.Button) 135 132 140 32; $go.Text = 'Build'
$play = Add-Ctl (New-Object Windows.Forms.Button) 285 132 140 32; $play.Text = 'Play'; $play.Enabled = $false
$status = Add-Ctl (New-Object Windows.Forms.Label) 15 175 590 22; $status.Text = 'Ready.'
$bar = Add-Ctl (New-Object Windows.Forms.ProgressBar) 15 200 592 20; $bar.Maximum = 600
$logbox = Add-Ctl (New-Object Windows.Forms.TextBox) 15 230 592 188
$logbox.Multiline = $true; $logbox.ScrollBars = 'Vertical'; $logbox.ReadOnly = $true
$logbox.Font = New-Object Drawing.Font 'Consolas', 8.5

$b1.Add_Click({
    $d = New-Object Windows.Forms.OpenFileDialog
    $d.Filter = 'Dreamcast disc image (*.cue;*.gdi;*.chd)|*.cue;*.gdi;*.chd|All files (*.*)|*.*'
    $d.Title = 'Pick your Sega Bass Fishing disc image'
    if ($d.ShowDialog() -eq 'OK') { $disc.Text = $d.FileName }
})
$b2.Add_Click({
    $d = New-Object Windows.Forms.FolderBrowserDialog
    $d.Description = 'Folder for the game (sbf.exe and its files go here)'
    if ($d.ShowDialog() -eq 'OK') { $out.Text = Join-Path $d.SelectedPath 'Sega Bass Fishing' }
})

$script:proc = $null; $script:quiet = 0; $script:logpath = $null; $script:step = 0; $script:exe = $null; $script:failed = $null
$queue = New-Object System.Collections.Concurrent.ConcurrentQueue[string]

$timer = New-Object Windows.Forms.Timer; $timer.Interval = 100
$timer.Add_Tick({
    # The setup writes everything to setup.log; read what is new.
    if ($script:logpath -and (Test-Path $script:logpath)) {
        try {
            $fs = New-Object IO.FileStream $script:logpath, 'Open', 'Read', 'ReadWrite'
            if ($fs.Length -gt $script:logpos) {
                [void]$fs.Seek($script:logpos, 'Begin'); $buf = New-Object byte[] ($fs.Length - $script:logpos)
                $n = $fs.Read($buf, 0, $buf.Length); $script:logpos += $n
                $text = $script:partial + [Text.Encoding]::UTF8.GetString($buf, 0, $n)
                $parts = $text -split "`n"; $script:partial = $parts[-1]
                foreach ($l in $parts[0..($parts.Count - 2)]) { $queue.Enqueue($l.TrimEnd("`r")) }
            }
            $fs.Close()
        } catch {}
    }
    $line = $null
    while ($queue.TryDequeue([ref]$line)) {
        if ($line -match '^@@STEP (\d+)/(\d+) (.*)') { $script:step = [int]$matches[1] - 1; $status.Text = "Step $($matches[1]) of $($matches[2]): $($matches[3])"; $bar.Value = [Math]::Min(600, $script:step * 100) }
        elseif ($line -match '^@@PCT (\d+)') { $bar.Value = [Math]::Min(600, $script:step * 100 + [int]$matches[1]) }
        elseif ($line -match '^@@DONE (.*)') { $script:exe = $matches[1] }
        elseif ($line -match '^@@FAIL (.*)') { $script:failed = $matches[1] -replace '\\n', "`r`n" }
        else { $logbox.AppendText($line + "`r`n") }
    }
    if ($script:proc -and $script:proc.HasExited -and $queue.IsEmpty -and ($script:exe -or $script:failed -or $script:quiet++ -gt 20)) {
        $timer.Stop(); $go.Enabled = $true; $b1.Enabled = $true; $b2.Enabled = $true
        if ($script:exe -and -not $script:failed) {
            $bar.Value = 600; $status.Text = 'Done. Press Play, or start sbf.exe in the install folder.'
            $play.Enabled = $true
            [Windows.Forms.MessageBox]::Show("Sega Bass Fishing is ready.`r`n`r`n$($script:exe)", 'Setup finished', 'OK', 'Information') | Out-Null
        } else {
            $msg = if ($script:failed) { $script:failed } else { 'Setup stopped unexpectedly.' }
            $status.Text = 'Setup did not finish. See the message and setup.log.'
            [Windows.Forms.MessageBox]::Show("$msg`r`n`r`nThe full log is setup.log in the install folder.", 'Setup did not finish', 'OK', 'Error') | Out-Null
        }
        $script:proc = $null
    }
})

$go.Add_Click({
    if (-not (Test-Path $python)) { [Windows.Forms.MessageBox]::Show("tools\python is missing. Unpack the whole download again.", 'Setup', 'OK', 'Error') | Out-Null; return }
    if (-not $disc.Text -or -not (Test-Path $disc.Text)) { [Windows.Forms.MessageBox]::Show('Pick your disc image first (the .cue or .gdi file).', 'Setup', 'OK', 'Warning') | Out-Null; return }
    $go.Enabled = $false; $play.Enabled = $false; $b1.Enabled = $false; $b2.Enabled = $false
    $logbox.Clear(); $bar.Value = 0; $script:quiet = 0; $script:exe = $null; $script:failed = $null; $script:step = 0
    $psi = New-Object Diagnostics.ProcessStartInfo $python
    $psi.Arguments = "-I `"$script`" --disc `"$($disc.Text)`" --out `"$($out.Text)`""
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $script:logpath = Join-Path $out.Text 'setup.log'; $script:logpos = 0; $script:partial = ''
    if (Test-Path $script:logpath) { Remove-Item $script:logpath -ErrorAction SilentlyContinue }
    $p = [Diagnostics.Process]::Start($psi)
    $script:proc = $p; $timer.Start()
})

$play.Add_Click({ if ($script:exe -and (Test-Path $script:exe)) { Start-Process -FilePath $script:exe -WorkingDirectory (Split-Path $script:exe) } })
$form.Add_FormClosing({ if ($script:proc -and -not $script:proc.HasExited) { try { $script:proc.Kill() } catch {} } })

# Unattended use (testing): setup.ps1 -Disc x.cue -Out folder runs without the window.
if ($args.Count -ge 4 -and $args[0] -eq '-Disc') {
    & $python -I $script --disc $args[1] --out $args[3]
    exit $LASTEXITCODE
}
[void]$form.ShowDialog()
