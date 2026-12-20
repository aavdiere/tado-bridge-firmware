#!/usr/bin/env bash
# Keep the tanoclo pull request checklist in issue #38 up to date.
#
# Reads the issue body, takes every line "- [ ] tanoclo/tanoclo#N ..." as a
# pull request to follow, and for each one:
#   - merged: ticks the box, appends "Merged YYYY-MM-DD." and comments;
#   - closed without merge: comments once (the box stays open for a decision);
#   - a review or a comment by someone other than the PR's author: comments
#     once with a link to it.
# Each comment carries a hidden marker (<!-- tanoclo-tracker:... -->), so a
# second run reports nothing twice. Ticked lines are not checked again.
#
# Needs gh with a token that can edit issues of this repository.
# Usage: tools/track-tanoclo-prs.sh [--dry-run]
#   --dry-run  print what would be posted and edited, change nothing.
# Environment: TRACK_REPO (default: this repository, from gh), TRACK_ISSUE
# (default 38), UPSTREAM (default tanoclo/tanoclo).
set -euo pipefail

DRY=0
[ "${1:-}" = "--dry-run" ] && DRY=1

UPSTREAM=${UPSTREAM:-tanoclo/tanoclo}
ISSUE=${TRACK_ISSUE:-38}
REPO=${TRACK_REPO:-$(gh repo view --json nameWithOwner -q .nameWithOwner)}

body=$(gh api "repos/$REPO/issues/$ISSUE" -q .body)
markers=$(gh api --paginate "repos/$REPO/issues/$ISSUE/comments" -q '.[].body' \
    | grep -o '<!-- tanoclo-tracker:[^ ]* -->' || true)

seen() { grep -qxF "<!-- tanoclo-tracker:$1 -->" <<<"$markers"; }

post() { # marker text
    local text="$2"$'\n\n'"<!-- tanoclo-tracker:$1 -->"
    if [ $DRY = 1 ]; then
        printf '[dry-run] comment on #%s:\n%s\n\n' "$ISSUE" "$text"
    else
        gh api -X POST "repos/$REPO/issues/$ISSUE/comments" -f body="$text" >/dev/null
    fi
    markers+=$'\n'"<!-- tanoclo-tracker:$1 -->"
}

new_body=$body
prs=$(grep -oE '^- \[ \] '"$UPSTREAM"'#[0-9]+' <<<"$body" | grep -oE '[0-9]+$' || true)

for n in $prs; do
    pr=$(gh api "repos/$UPSTREAM/pulls/$n")
    state=$(jq -r .state <<<"$pr")
    merged_at=$(jq -r '.merged_at // empty' <<<"$pr")
    author=$(jq -r .user.login <<<"$pr")
    url=$(jq -r .html_url <<<"$pr")

    # Reviews (not the author's own) and conversation comments by others.
    while IFS=$'\t' read -r id who what link; do
        [ -n "$id" ] || continue
        seen "review-$n-$id" && continue
        post "review-$n-$id" "$UPSTREAM#$n: $what by @$who: $link"
    done < <(gh api --paginate "repos/$UPSTREAM/pulls/$n/reviews" \
                -q ".[] | select(.user.login != \"$author\") | [.id, .user.login, (\"review, \" + (.state | ascii_downcase | gsub(\"_\"; \" \"))), .html_url] | @tsv"
             gh api --paginate "repos/$UPSTREAM/issues/$n/comments" \
                -q ".[] | select(.user.login != \"$author\") | [.id, .user.login, \"comment\", .html_url] | @tsv"
             gh api --paginate "repos/$UPSTREAM/pulls/$n/comments" \
                -q ".[] | select(.user.login != \"$author\") | [.id, .user.login, \"code comment\", .html_url] | @tsv")

    if [ -n "$merged_at" ]; then
        day=${merged_at%%T*}
        new_body=$(sed -E "s|^- \[ \] ($UPSTREAM#$n )(.*)$|- [x] \1\2 Merged $day.|" <<<"$new_body")
        seen "merged-$n" || post "merged-$n" "$UPSTREAM#$n merged on $day: $url. Ticked in the checklist; check the follow-ups under \"After merge\"."
    elif [ "$state" = closed ]; then
        seen "closed-$n" || post "closed-$n" "$UPSTREAM#$n was closed without merge: $url. Needs an owner decision; note it in the checklist and tick the box."
    fi
done

if [ "$new_body" != "$body" ]; then
    if [ $DRY = 1 ]; then
        echo "[dry-run] new issue body:"; diff <(echo "$body") <(echo "$new_body") || true
    else
        gh api -X PATCH "repos/$REPO/issues/$ISSUE" -f body="$new_body" >/dev/null
    fi
fi
echo "checked: ${prs//$'\n'/ }"
