# Hourly (scheduled task "S10 battery check"): ask the phone for its battery over SSH and show a
# Windows notification when it is at 20% or less and not charging, once per level (20/15/10/5).
# If the phone is unreachable and was last seen low, say it has probably run flat.
# Read-only on the phone; state is kept in S10-backups\battery-state.json.
$state = Join-Path "$env:USERPROFILE\S10-backups" "battery-state.json"
New-Item -ItemType Directory -Force (Split-Path $state) | Out-Null
$s = @{ cap = $null; warned = 100; seen = $null; flatNoted = $false }
if (Test-Path $state) { try { $o = Get-Content $state -Raw | ConvertFrom-Json; $o.PSObject.Properties | ForEach-Object { $s[$_.Name] = $_.Value } } catch {} }

function Notify($title, $body) {
	[Windows.UI.Notifications.ToastNotificationManager, Windows.UI.Notifications, ContentType = WindowsRuntime] | Out-Null
	[Windows.Data.Xml.Dom.XmlDocument, Windows.Data.Xml.Dom.XmlDocument, ContentType = WindowsRuntime] | Out-Null
	$xml = New-Object Windows.Data.Xml.Dom.XmlDocument
	$xml.LoadXml("<toast><visual><binding template='ToastGeneric'><text>$title</text><text>$body</text></binding></visual></toast>")
	$app = '{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\WindowsPowerShell\v1.0\powershell.exe'
	[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier($app).Show([Windows.UI.Notifications.ToastNotification]::new($xml))
}

$out = ssh -o ConnectTimeout=10 -o BatchMode=yes s10 'cat /sys/class/power_supply/battery/capacity /sys/class/power_supply/battery/status' 2>$null
if ($LASTEXITCODE -eq 0 -and $out.Count -ge 2) {
	$cap = [int]$out[0]; $status = $out[1].Trim()
	$s.cap = $cap; $s.seen = (Get-Date -Format 'yyyy-MM-dd HH:mm'); $s.flatNoted = $false
	if ($status -ne 'Discharging') {
		$s.warned = 100                             # charging: warn afresh next time
	} else {
		$level = @(20, 15, 10, 5) | Where-Object { $cap -le $_ } | Sort-Object | Select-Object -First 1
		if ($level -and $level -lt $s.warned) {
			Notify "S10 battery $cap%" "Please charge the phone. It shuts down cleanly at 3%."
			$s.warned = $level
		}
	}
} elseif ($s.cap -ne $null -and [int]$s.cap -le 20 -and -not $s.flatNoted) {
	Notify "S10 not reachable" "Last seen at $($s.cap)% ($($s.seen)); it has probably run flat. Plug it in."
	$s.flatNoted = $true
}
$s | ConvertTo-Json | Set-Content $state
