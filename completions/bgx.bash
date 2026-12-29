# Bash 3.2+; source this file or install as bash-completion/completions/bgx.
_bgx_complete() {
  local IFS=$' \t\n'
  local cur=${COMP_WORDS[COMP_CWORD]} cmd=${COMP_WORDS[1]} word name state rest candidate
  local i count=0 tail_value=0 has_tail=0 has_follow=0 has_force=0 has_dry_run=0
  local selected=' ' name_filter='' header=1 has_all=0 has_running=0
  local has_clear=0 has_replace=0 has_cwd=0 cwd_value=0 has_json=0 has_quiet=0 has_path=0
  local subcommands='start s restart stop rename list ls info log remove rm prune help version'
  local top_options='-h --help -V --version'
  local -a candidates
  COMPREPLY=()
  candidates=()

  for ((i = 1; i < COMP_CWORD; i++)); do
    [[ ${COMP_WORDS[i]} == -- ]] && return 0
  done
  if ((COMP_CWORD == 1)); then
    if [[ $cur == -* ]]; then candidates=($top_options)
    else candidates=($subcommands)
    fi
  elif [[ $cmd == help || $cmd == -h || $cmd == --help ]]; then
    if ((COMP_CWORD == 2)); then
      if [[ $cur == -* ]]; then candidates=($top_options)
      else candidates=($subcommands)
      fi
    fi
  else
    for ((i = 2; i < COMP_CWORD; i++)); do
      word=${COMP_WORDS[i]}
      if ((tail_value)); then tail_value=0; continue; fi
      if ((cwd_value)); then cwd_value=0; continue; fi
      case $word in
        -h|--help) return 0 ;;
        -r|--replace) [[ $cmd == start || $cmd == s ]] || return 0; has_replace=1 ;;
        -C|--cwd) [[ $cmd == start || $cmd == s ]] || return 0; has_cwd=1; cwd_value=1 ;;
        --all) has_all=1 ;;
        -n|--tail) [[ $cmd == log ]] || return 0; has_tail=1; tail_value=1 ;;
        -f|--follow) has_follow=1 ;;
        --clear) [[ $cmd == log ]] || return 0; has_clear=1 ;;
        -p|--path) [[ $cmd == log ]] || return 0; has_path=1 ;;
        --force) has_force=1 ;;
        --dry-run) has_dry_run=1 ;;
        --running) has_running=1 ;;
        --json) [[ $cmd == list || $cmd == ls || $cmd == info ]] || return 0; has_json=1 ;;
        -q|--quiet) [[ $cmd == list || $cmd == ls ]] || return 0; has_quiet=1 ;;
        -*) return 0 ;;
        *) count=$((count + 1)); selected="$selected$word " ;;
      esac
    done
    ((tail_value)) && return 0
    if ((cwd_value)); then
      while IFS= read -r candidate; do
        COMPREPLY+=("$candidate")
      done < <(compgen -d -- "$cur")
      return 0
    fi
    case $cmd in
      start|s)
        if [[ $cur == -* ]]; then
          if ((count <= 1)); then
            candidates=(-- -h --help)
            ((has_replace)) || candidates+=(-r --replace)
            ((has_cwd)) || candidates+=(-C --cwd)
          fi
        elif ((count == 0 && has_replace)); then
          name_filter=usable
        elif ((count == 1)); then
          candidates=(--)
        fi
        ;;
      stop)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          ((!has_all && !count)) && candidates+=(--all)
        elif ((!has_all)); then
          name_filter=running
        fi
        ;;
      remove|rm)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          ((has_force)) || candidates+=(--force)
        elif ((has_force)); then
          name_filter=all
        else
          name_filter=exited
        fi
        ;;
      restart)
        if [[ $cur == -* ]]; then candidates=(-h --help)
        else name_filter=usable
        fi
        ;;
      rename)
        if [[ $cur == -* ]]; then candidates=(-h --help)
        elif ((count == 0)); then name_filter=usable
        fi
        ;;
      info)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          ((has_json)) || candidates+=(--json)
        elif ((count == 0)); then name_filter=all
        fi
        ;;
      log)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          if ((!has_clear && !has_path)); then
            ((has_tail)) || candidates+=(-n --tail)
            ((has_follow)) || candidates+=(-f --follow)
            ((has_tail || has_follow)) || candidates+=(--clear -p --path)
          fi
        elif ((count == 0)); then
          if ((has_clear)); then name_filter=usable
          else name_filter=all
          fi
        fi
        ;;
      prune)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          ((has_dry_run)) || candidates+=(--dry-run)
        fi
        ;;
      list|ls)
        if [[ $cur == -* ]]; then
          candidates=(-h --help)
          ((has_running)) || candidates+=(--running)
          ((has_json || has_quiet)) || candidates+=(--json -q --quiet)
        fi
        ;;
      version|-V|--version)
        [[ $cur == -* ]] && candidates=(-h --help)
        ;;
    esac
    if [[ -n $name_filter ]]; then
      # Names contain no whitespace. Keep rows even when list reports a damaged
      # record and exits nonzero; stderr must not interrupt the prompt.
      while read -r name state rest; do
        if ((header)); then header=0; continue; fi
        [[ -z $name || $selected == *" $name "* ]] && continue
        case $name_filter in
          all) ;;
          running) [[ $state == running ]] || continue ;;
          exited) [[ $state == exited ]] || continue ;;
          usable) [[ $state == running || $state == exited ]] || continue ;;
        esac
        candidates+=("$name")
      done < <(command "${COMP_WORDS[0]}" list 2>/dev/null)
    fi
  fi
  for candidate in "${candidates[@]}"; do
    [[ $candidate == "$cur"* ]] && COMPREPLY+=("$candidate")
  done
  return 0
}

complete -F _bgx_complete bgx
