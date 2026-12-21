# S10 terminal look for login shells: a short prompt and coloured man pages, in the
# theme's palette slots (12 = highlight, 8 = dim, 6 = accent), so they follow s10-theme.
case "$-" in *i*) ;; *) return 0 2>/dev/null ;; esac
# the folder in the highlight colour, then a dim ">" (instead of the 30-character hostname)
PS1='\[\033[38;5;12m\]\w\[\033[0m\] \[\033[38;5;8m\]>\[\033[0m\] '
# man/less: headings in the highlight colour, underlined words in the accent colour
export LESS_TERMCAP_md="$(printf '\033[1;38;5;12m')"
export LESS_TERMCAP_us="$(printf '\033[38;5;6m')"
export LESS_TERMCAP_ue="$(printf '\033[0m')"
export LESS_TERMCAP_me="$(printf '\033[0m')"
export LESS_TERMCAP_so="$(printf '\033[38;5;0;48;5;12m')"
export LESS_TERMCAP_se="$(printf '\033[0m')"
export GROFF_NO_SGR=1
