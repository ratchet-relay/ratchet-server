# SPDX-License-Identifier: Apache-2.0
#
# The option parser of every bash tool, pasted into each script when it is configured. It follows
# the rules of cli_getopt (src/cli/cli_args.c), so a bash tool and a C tool read options the same
# way. The script sets PROG before it calls rr_getopts.
#
# rr_getopts SHORT LONG VAR "$@" reads the next option into VAR, like the getopts builtin it wraps.
# SHORT is a getopts string ("hvD:"). LONG lists the long names; a name that takes a value ends
# in ':' ("config: force help version"). VAR, a name that does not start with _rr_, gets the short
# letter or the long name, and OPTARG the value. A long value follows = or comes in the next word;
# a short one is attached or in the next word. A value in the next word that starts with '-' (other than "-" alone) is refused. A
# long name may be cut to an unambiguous prefix. An argument that is not an option is added to
# RR_OPERANDS and parsing goes on after it; "--" ends the options. A wrong option prints the
# reason and exits 2.
#
# Exit codes, the table of CLI_EXIT_* in src/cli/cli_args.h: 0 done, 1 failed, 2 usage, 3 no
# answer (rr_ctl status: not running), 4 committed but not finished within the wait, 5 dry run, 6
# degraded, 7 unhealthy, 8 not taken (busy or stopping within -t), 10 skipped.

RR_OPERANDS=()

rr_usage_exit() {
	echo "$PROG: $*" >&2
	echo "Run '$PROG --help' for the options." >&2
	exit 2
}

rr_getopts() {
	local _rr_short=$1 _rr_long=$2 _rr_var=$3 _rr_opt _rr_prev _rr_name _rr_n _rr_entry _rr_match=""
	local _rr_count=0
	shift 3

	while ! getopts ":${_rr_short}-:" _rr_opt "$@"; do
		_rr_prev=$((OPTIND - 1))

		if [ "$_rr_prev" -ge 1 ] && [ "${!_rr_prev}" = "--" ]; then
			while [ "$OPTIND" -le $# ]; do
				RR_OPERANDS+=("${!OPTIND}")
				OPTIND=$((OPTIND + 1))
			done

			return 1
		fi

		[ "$OPTIND" -le $# ] || return 1
		RR_OPERANDS+=("${!OPTIND}")
		OPTIND=$((OPTIND + 1))
	done

	case $_rr_opt in
	-)
		_rr_name=${OPTARG%%=*}

		for _rr_entry in $_rr_long; do
			_rr_n=${_rr_entry%:}

			if [ "$_rr_n" = "$_rr_name" ]; then
				_rr_match=$_rr_entry
				_rr_count=1
				break
			fi

			case $_rr_n in
			"$_rr_name"*)
				_rr_match=$_rr_entry
				_rr_count=$((_rr_count + 1))
				;;
			esac
		done

		[ -n "$_rr_name" ] && [ "$_rr_count" -ge 1 ] || rr_usage_exit "unknown option: --$_rr_name"
		[ "$_rr_count" -eq 1 ] || rr_usage_exit "--$_rr_name is ambiguous: write the whole name"
		_rr_n=${_rr_match%:}

		if [ "$_rr_match" = "$_rr_n" ]; then
			case $OPTARG in
			*=*) rr_usage_exit "--$_rr_n takes no value" ;;
			esac

			OPTARG=
		else
			case $OPTARG in
			*=*)
				OPTARG=${OPTARG#*=}
				;;
			*)
				[ "$OPTIND" -le $# ] || rr_usage_exit "--$_rr_n needs a value"
				OPTARG=${!OPTIND}

				case $OPTARG in
				-?*) rr_usage_exit "--$_rr_n takes a value: write --$_rr_n=VALUE" ;;
				esac

				OPTIND=$((OPTIND + 1))
				;;
			esac
		fi

		printf -v "$_rr_var" '%s' "$_rr_n"
		;;
	\?)
		rr_usage_exit "unknown option: -$OPTARG"
		;;
	:)
		rr_usage_exit "-$OPTARG needs a value"
		;;
	*)
		_rr_prev=$((OPTIND - 1))

		case $_rr_short in
		*"$_rr_opt:"*)
			if [ "${!_rr_prev}" = "$OPTARG" ]; then
				case $OPTARG in
				-?*) rr_usage_exit "-$_rr_opt takes a value: write -${_rr_opt}VALUE" ;;
				esac
			fi
			;;
		esac

		printf -v "$_rr_var" '%s' "$_rr_opt"
		;;
	esac
}
