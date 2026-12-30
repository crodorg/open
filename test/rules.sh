#!/bin/sh
# rules.sh — the rules engine on scratch rule files: quoting, variables, verbs,
# snapshots, redo, errors. Runs open -n (prints the action, launches nothing).
set -u
here=$(cd "$(dirname "$0")" && pwd)
OPEN=${OPEN:-$here/../open-test}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT INT TERM
export NOTIFY_CMD=true OPENER_TMPDIR="$t/tmp"
unset Z
pass=0 fail=0
n=0

check() {   # check NAME GLOB OUTPUT
	case $3 in
	$2) pass=$((pass + 1)) ;;
	*)  fail=$((fail + 1))
	    printf 'FAIL %s\n  want: %s\n  got:  %s\n' "$1" "$2" "$3" ;;
	esac
}
# r RULES ARG… — write RULES to a fresh file, run open -n on it
r() {
	n=$((n + 1))
	printf '%s\n' "$1" > "$t/r$n"
	shift
	OPEN_RULES=$t/r$n "$OPEN" -n "$@" </dev/null 2>&1
}

check quote     "run echo q"   "$(r "data matches 'a b'
plumb run echo q" 'a b')"
check quote-q   "run echo q"   "$(r "data is 'it''s'
plumb run echo q" "it's")"
check empty-q   "run echo \[\] x"   "$(r "data is x
plumb run echo [''] \$data" x)"
check join      "run echo ac"  "$(r "x='b|c'

data matches 'a('\$x')'
plumb run echo \$data" ac)"
check literal   'run echo $data' "$(r "y='\$data'

data is a
plumb run echo \$y" a)"
check default   "run echo def" "$(r "Z=def

data is a
plumb run echo \$Z" a)"
check env-wins  "run echo env" "$(Z=env r "Z=def

data is a
plumb run echo \$Z" a)"
check no-split  "run printf <%s> a b" "$(r "data matches '.*'
plumb run printf <%s> \$data" 'a b')"
check unset     '*rules:2: $NOPE unset*' "$(r "data is a
plumb run echo \$NOPE" a)"
check unset-pat "run echo ok"  "$(r "data is a\$NOPE
plumb run echo ok" a)"
check attr-empty "run echo ok" "$(r "addr is ''
plumb run echo ok" a)"
check neg       "run echo ok"  "$(r "data !is foo
plumb run echo ok" a)"
check neg-nocap 'rules:2: $1 unset' "$(r "data !matches '(x)'
plumb run echo \$1" a | sed 's/^open: //')"
in='host in youtube.com $EMPTY
plumb run echo yt'
check in-sub    "run echo yt"  "$(r "EMPTY=
$in" 'https://www.youtube.com/x')"
check in-exact  "run echo yt"  "$(r "EMPTY=
$in" 'https://youtube.com/x')"
check in-not    "*not found*"  "$(r "EMPTY=
$in" 'https://notyoutube.com/x')"
check in-empty  "*not found*"  "$(r "EMPTY=

host in \$EMPTY
plumb run echo yt" 'https://youtube.com/x')"
check in-split  "run echo yt"  "$(L='a.org youtube.com' r 'host in $L
plumb run echo yt' 'https://m.youtube.com/')"
check gt        "run echo big" "$(r "data gt 10
plumb run echo big" 11)"
check gt-not    "*not found*"  "$(r "data gt 10
plumb run echo big" 10)"
check gt-over   "*not found*"  "$(r "data gt 1
plumb run echo big" 99999999999999999999)"
check gt-text   "*not found*"  "$(r "data gt 1
plumb run echo big" 12x)"
check cap       "run echo a/bc" "$(r "data matches '(a)(.*)'
plumb run echo \$1/\$2" abc)"
check cap-none  "run echo \[\]" "$(r "data matches 'x(y)?'
plumb run echo [\$1]" x)"
check restore   '*$1 unset*'   "$(r "data matches '(a).*'
data is never
plumb run echo no

data is abc
plumb run echo \$1" abc)"
check restore-file '*$file unset*' "$(r "arg isfile $t/r1
data is never
plumb run echo no

data is x
plumb run echo \$file" x)"
check attr-add  "run echo 7"   "$(r "data is a
attr add addr=7
plumb redo b

addr is 7
plumb run echo \$addr" a)"
check attr-gone '*$addr unset*' "$(r "attr add addr=7
data is never
plumb run echo no

data is a
plumb run echo \$addr" a)"
check redo      "run echo inner" "$(r "data is start
plumb redo inner

data is inner
plumb run echo inner" start)"
check redo-fall "run echo fell" "$(r "data is start
plumb redo inner

data is start
plumb run echo fell" start)"
check redo-src  "run echo open" "$(r "data is start
plumb redo inner

data is inner
plumb run echo \$src" start)"
check redo-deep "*redo deeper than 4*" "$(r "data matches '.*'
plumb redo x\$data" a)"
check none      "*not found: a*" "$(r "data is a
plumb none

data is a
plumb run echo after" a)"
check none-redo "run echo after" "$(r "data is a
plumb redo b

data is b
plumb none

data is a
plumb run echo after" a)"
check isfile    "run echo $t/r1" "$(r "arg isfile \$data
plumb run echo \$file" "$t/./x/../r1")"
check isfile-rel "run echo $t/r1" "$(cd "$t" && r "arg isfile \$data
plumb run echo \$file" r1)"
check isdir     "run echo $t" "$(r "arg isdir \$data
plumb run echo \$dir" "$t/")"
check wdir      "run echo $t/r1" "$(r "arg isfile \$data
plumb run echo \$file" -d "$t" r1)"
check exists    "*not found*"  "$(r "arg exists \$data
plumb run echo x" "$t/nope")"
check comment   "run echo ok"  "$(r "# a comment
data is a
plumb run echo ok" a)"
check ext       "run echo pdf" "$(r "data is https://x.org/a.b/C.PDF?q=1.zip#f.gz
plumb run echo \$ext" 'https://x.org/a.b/C.PDF?q=1.zip#f.gz')"
check ext-host  "run echo \[\]" "$(r "data matches 'https://.*'
plumb run echo [\$ext]" 'https://example.mov')"
check host      "run echo <::1>" "$(r "data matches '.*'
plumb run echo <\$host>" 'http://u:p@[::1]:80/x')"
check host-bare "run echo example.com" "$(r "data matches '.*'
plumb run echo \$host" 'Example.COM:8080/x')"
check verbose   "*rules:3*"     "$(n=$((n + 1)); printf '# x\n\ndata is a\nplumb run echo v\n' > "$t/v"
	OPEN_RULES=$t/v "$OPEN" -n -v a </dev/null 2>&1)"
check missing   "*cannot read the rules: $t/none*" "$(OPEN_RULES=$t/none "$OPEN" -n a </dev/null 2>&1)"
check e-after   "*rules:3: a pattern after plumb*" "$(r "data is a
plumb run echo
data is b" a)"
check e-verb    "*rules:1: unknown verb: frob*" "$(r "data frob a
plumb run echo" a)"
check e-noplumb "*rules:1: a rule set without plumb*" "$(r "data is a

data is b
plumb run echo" a)"
check e-quote   "*rules:1: unclosed quote*" "$(r "data is 'a
plumb run echo" a)"
check e-act     "*unknown action: frob*" "$(r "data is a
plumb frob x" a)"
check e-negfetch "*fetch cannot be negated*" "$(r "arg !fetch \$data
plumb run echo" a)"
check e-regex   "*rules:1: bad regex*" "$(r "data matches '('
plumb run echo" a)"

# a real run: data with spaces and a leading - reach argv as one word
n=$((n + 1))
printf "data matches '.*'\nplumb run printf '<%%s>' \$data\n" > "$t/r$n"
check argv-word "<-a b>" "$(OPEN_RULES=$t/r$n "$OPEN" -- '-a b' </dev/null 2>&1)"

printf '%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
