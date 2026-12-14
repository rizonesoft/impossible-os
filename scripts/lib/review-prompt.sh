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

# The designated TODO path token on the first line, or nothing.
# Anchors on the first whitespace-delimited token containing `todo/` (whether or not it ends
# with `.md`), so a malformed or whitespace-split first path (e.g. `todo/a b.md ... todo/other.md`
# or `todo/a,b.md ... todo/other.md`) is returned as-is for canonical validation to reject instead
# of skipping ahead to a later TODO reference. Only outer balanced wrappers and trailing sentence
# punctuation (:,;) are stripped.
review_prompt_todo_path() {
    local pat='(^|[[:space:]])([^[:space:]]*todo/[^[:space:]]*)' tok
    if [[ "$1" =~ $pat ]]; then
        tok="${BASH_REMATCH[2]}"
        while [[ "$tok" == "("* || "$tok" == '`'* || "$tok" == '"'* || "$tok" == "'"* ]]; do
            tok="${tok:1}"
        done
        while [[ "$tok" == *")" || "$tok" == *'`' || "$tok" == *'"' || "$tok" == *"'" || "$tok" == *":" || "$tok" == *"," || "$tok" == *";" ]]; do
            tok="${tok%?}"
        done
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
# `section N` anywhere after the path.
review_prompt_section_of() {
    local todo_tok rest found="" nocase=0
    todo_tok="$(review_prompt_todo_path "$1")"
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
