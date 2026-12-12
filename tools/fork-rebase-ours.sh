#!/bin/bash
# Rebase s10-downstream onto upstream when upstream also touched our S10 packages: our
# version wins for every path that exists in the backup tag; anything else is upstream's.
# Run after fork-rebase.sh stopped on a conflict (it aborts that attempt first).
set -e
cd ~/.local/var/pmbootstrap/cache_git/pmaports
tag=$(git tag -l 's10-before-rebase-*' | sort | tail -1)
git rebase --abort 2>/dev/null || true
git reset -q --hard "$tag"
export GIT_EDITOR=true
git -c user.name=khan -c user.email=khan@localhost rebase -X theirs origin/main || true
n=0
while [ -d .git/rebase-merge ] || [ -d .git/rebase-apply ]; do
	n=$((n + 1)); [ $n -gt 200 ] && { echo "too many conflict rounds"; exit 1; }
	for f in $(git diff --name-only --diff-filter=U); do
		# the version this commit had in our history; if the commit removed it, remove it
		c=$(cat .git/rebase-merge/stopped-sha 2>/dev/null || git rev-parse REBASE_HEAD)
		if git cat-file -e "$c:$f" 2>/dev/null; then
			git show "$c:$f" > "$f"; git add "$f"
		else
			git rm -q --cached "$f" 2>/dev/null || true; rm -f "$f"
		fi
	done
	git -c user.name=khan -c user.email=khan@localhost rebase --continue || true
done
echo "rebased: $(git rev-list --count origin/main..HEAD) commits on $(git log -1 --format='%h %cd' --date=short origin/main)"
for d in device/downstream/device-samsung-beyond1lte-downstream device/downstream/linux-samsung-beyond1lte-downstream \
         device/downstream/firmware-samsung-beyond1lte device/downstream/s10-terminal main/fbterm; do
	if git diff --quiet "$tag" HEAD -- "$d"; then echo "same  $d"; else echo "DIFF  $d"; git diff --stat "$tag" HEAD -- "$d" | tail -3; fi
done
git ls-files device/archived | grep -i beyond1lte | head -5
