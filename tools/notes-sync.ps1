# Notes sync, PC side: keep C:\Users\irfan\Notes and the phone's ~/notes the same, with history.
# Git over the existing SSH login (alias s10): no new port, nothing on GitHub, not in Samba.
# Run by hand (PowerShell: tools\notes-sync.ps1) or nightly from pc-backup-phone.ps1.
# Order: commit on the phone, commit here, merge the phone's history in, push the result back.
# If the same lines changed on both sides, the merge stops and nothing is pushed: open the
# Notes folder, fix the marked lines, commit, and run this again.
param([string]$Notes = "$env:USERPROFILE\Notes")
$log = "$env:USERPROFILE\S10-backups\notes-sync.log"
New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
function Log($msg) { "$(Get-Date -Format 'yyyy-MM-dd HH:mm') $msg" | Add-Content $log; Write-Output $msg }

ssh -o ConnectTimeout=8 -o BatchMode=yes s10 true 2>$null
if ($LASTEXITCODE -ne 0) { Log "notes: phone not reachable, skipped"; exit 0 }

$phone = ssh -o BatchMode=yes s10 s10-notes-commit 2>&1
if ($LASTEXITCODE -ne 0) { Log "notes: FAILED on the phone: $phone"; exit 1 }

if (-not (Test-Path "$Notes\.git")) {
	# keep the phone's LF line endings: Git for Windows would otherwise rewrite every file to
	# CRLF on checkout, and the next sync would commit them all as changed
	git clone -q -c core.autocrlf=false s10:notes $Notes 2>&1 | Out-Null   # set before checkout, kept in the copy's config
	if ($LASTEXITCODE -ne 0) { Log "notes: FAILED to clone from the phone"; exit 1 }
	git -C $Notes config user.name "PC"
	git -C $Notes config user.email "farmer@pc"
	Log "notes: first copy in $Notes ($phone)"
	exit 0
}

git -C $Notes add -A
git -C $Notes diff --cached --quiet
if ($LASTEXITCODE -ne 0) { git -C $Notes commit -q -m "pc $(Get-Date -Format 'yyyy-MM-dd HH:mm')" }

git -C $Notes pull -q --no-rebase --no-edit origin main 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) {
	Log "notes: CONFLICT - the same lines changed on the phone and the PC; fix the marked files in $Notes, commit, run again"
	exit 1
}
git -C $Notes push -q origin main 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { Log "notes: FAILED to push to the phone"; exit 1 }
Log "notes: in sync ($(git -C $Notes log -1 --format='%h %s'))"
