# shellcheck shell=bash
# Reads a review prompt's first line, its TODO path and its section, in memory.
# Sourced by scripts/codex-dispatch.sh, scripts/codex-bg-dispatch.sh and
# scripts/overnight/review-broker-codex-dispatch.sh, so all three attribute a
# prompt the same way. No pipeline: a reader that exits early (sed q, head -1)
# closes the pipe, and under pipefail the writer's SIGPIPE ends the dispatcher
# once the prompt outgrows the pipe buffer (2026-11-21, a whole-file inventory).

# The first line holding a non-space character (its leading spaces kept), or
# nothing. Two start-anchored regex matches, each one forward pass: the first
# takes every whitespace-only line before it (greedy whitespace, then the last
# newline of that run), the second takes the line. A per-line loop re-copies
# the rest of the prompt for each blank line, and the `%%`/`##` glob removals
# and end-anchored regexes retry from each position: all quadratic.
review_prompt_first_line() {
    local s="$1" line nl=$'\n'
    [[ "$s" =~ ^([[:space:]]*$nl)? ]]
    s="${s:${#BASH_REMATCH[0]}}"
    [[ "$s" =~ ^([^$nl]*) ]]
    line="${BASH_REMATCH[1]}"
    [[ "$line" =~ [^[:space:]] ]] && printf '%s' "$line"
    return 0
}

# Strip outer balanced wrappers and trailing sentence punctuation (:,;) in linear O(n) time
# (two anchored ERE passes, zero per-character copying).
_review_prompt_strip_wrappers() {
    local tok="$1"
    local lead='^([(`"'\'']*)'
    local trail='^(([^)`"'\'':,;]*[)`"'\'':,;]+)*[^)`"'\'':,;]+)'
    [[ "$tok" =~ $lead ]] && tok="${tok:${#BASH_REMATCH[1]}}"
    if [[ "$tok" =~ $trail ]]; then
        tok="${BASH_REMATCH[1]}"
    else
        tok=""
    fi
    printf '%s' "$tok"
}

# The designated TODO path token on the first line, or nothing.
# For marked prompts (`[review-kind: <kind>] <tok> ...`), inspects ONLY the designated token
# immediately following the review-kind header and never searches later prose for a replacement
# path: a malformed or whitespace-split first path (e.g. `todo /a.md ... todo/other.md`,
# `todo/a b.md ... todo/other.md`, `todo/a,b.md ... todo/other.md`) is returned as-is for
# canonical validation to reject, while non-path prose (e.g. `just some words`) returns empty so
# the dispatcher refuses with "names its TODO and section on the first line".
review_prompt_todo_path() {
    local line="$1" tok="" rest=""
    local marker='^[[:space:]]*\[review-kind:[[:space:]]*[a-zA-Z-]+\]'
    if [[ "$line" =~ $marker ]]; then
        rest="${line:${#BASH_REMATCH[0]}}"
        if [[ "$rest" =~ ^[[:space:]]+([^[:space:]]+) ]]; then
            tok="$(_review_prompt_strip_wrappers "${BASH_REMATCH[1]}")"
            if [[ "$tok" == todo* || "$tok" == *todo/* || "$tok" == *.md || "$tok" == *.md/* ]]; then
                printf '%s' "$tok"
            fi
        elif [[ "$rest" =~ ^([^[:space:]]+) ]]; then
            tok="${BASH_REMATCH[1]}"
            if [[ "$tok" == todo* || "$tok" == *todo/* || "$tok" == *.md || "$tok" == *.md/* ]]; then
                printf '%s' "]$tok"
            fi
        fi
        return 0
    fi
    local pat='(^|[[:space:]])([^[:space:]]*todo/[^[:space:]]*)'
    if [[ "$line" =~ $pat ]]; then
        tok="$(_review_prompt_strip_wrappers "${BASH_REMATCH[2]}")"
        printf '%s' "$tok"
    fi
    return 0
}

# Whether a TODO path is in canonical repo-relative form (matches lane_bus._todo_file_ok):
# starts with todo/, ends with .md, `/`-separated, no empty, `.` or `..` segments, and only
# [A-Za-z0-9._/-] characters.
review_prompt_todo_is_canonical() {
    local p="$1" seg
    [[ -n "$p" && "$p" == todo/*.md && "$p" != *\\* && "$p" =~ ^[A-Za-z0-9._/-]+$ ]] || return 1
    local IFS='/'
    local -a parts
    read -ra parts <<< "$p"
    (( ${#parts[@]} >= 2 )) || return 1
    for seg in "${parts[@]}"; do
        [[ -n "$seg" && "$seg" != "." && "$seg" != ".." ]] || return 1
    done
    return 0
}

# The section number after the designated TODO path: `section N` or the section glyph
# straight after it, else `sN` straight after it (the form item prompts use;
# anchored, so `x86 s3 sleep` later in the prompt is not a section), else
# `section N` anywhere after the path. Optional $2 passes an already-extracted TODO path
# so callers do not parse the token twice.
review_prompt_section_of() {
    local todo_tok="${2-}" rest found="" nocase=0
    if [[ -z "$todo_tok" ]]; then
        todo_tok="$(review_prompt_todo_path "$1")"
    fi
    if [[ -n "$todo_tok" ]]; then
        rest="${1#*"$todo_tok"}"
    else
        rest="${1#*.md}"
    fi
    local sect='(section[[:space:]_:-]*|§[[:space:]]*)([0-9]+)'
    shopt -q nocasematch && nocase=1
    shopt -s nocasematch
    if [[ "$rest" =~ ^[[:space:]]*$sect ]]; then
        found="${BASH_REMATCH[2]}"
    fi
    shopt -u nocasematch
    if [[ -z "$found" && "$rest" =~ ^[[:space:]]*s([0-9]+)([^[:alnum:]]|$) ]]; then
        found="${BASH_REMATCH[1]}"
    fi
    if [[ -z "$found" ]]; then
        shopt -s nocasematch
        [[ "$rest" =~ $sect ]] && found="${BASH_REMATCH[2]}"
        shopt -u nocasematch
    fi
    [[ "$nocase" -eq 1 ]] && shopt -s nocasematch
    printf '%s' "$found"
    return 0
}
