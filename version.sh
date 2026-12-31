#!/bin/sh
# Prints the commit and its date for the message at the start.
cd "$(dirname "$0")" || exit 1

# an archive of git or GitHub: git has replaced the content of the file
read -r commit date < version.txt
case "$commit" in
    *Format*) ;;
    *) echo "commit $(echo "$commit" | cut -c1-10) ($date)"; exit 0 ;;
esac

# only the repository of the project itself, not one around it
if [ -e .git ] && commit=$(git rev-parse --short=10 HEAD 2>/dev/null); then
    # every build changes the translations
    git diff --quiet HEAD -- . ':!po' 2>/dev/null || commit="$commit-dirty"
    echo "commit $commit ($(git log -1 --format=%cs))"
else
    echo "unknown commit"
fi
