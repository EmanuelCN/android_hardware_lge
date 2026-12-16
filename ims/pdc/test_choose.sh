#!/bin/sh
# Checks the MBN choice against LG's lists and MBNs from a stock G7 (judyln)
# firmware. Build lge_ims_pdc for the host with stub android/log.h and
# sys/system_properties.h, then:
#   test_choose.sh <host lge_ims_pdc> <modem_pr/mcfg/configs dir>
B=$1 C=$2 L=$2/mcfg_sw/dig_lge G=mcfg_sw/generic_ fail=0
t() {
    r=$($B choose "$C" "$L/$1.txt" "$2" "$3")
    [ "$r" = "$G/$4/mcfg_sw.mbn" ] || { echo "FAIL $1 $2 $3: $r"; fail=1; }
}
t neo_glob 8939100012345678901 22210 neo_lao_/global/row/commerci  # Vodafone IT
t neo_glob - - neo_lao_/global/row/commerci                       # no SIM data
t neo_open 8901260123456789012 310260 neo_lao_/na/gsm/tmo/tmo      # ICCID
t neo_open - 310410 neo_lao_/na/gsm/att/att_open                   # MCC/MNC only
t neo_open 8914800000000000000 311480 neo_vzw/na/verizon/hvolte
t neo_open 8939100012345678901 22210 neo_usc_/common/row/row_usc   # list default
t neo_tmo_ 8939100012345678901 22210 neo_lao_/na/gsm/tmo/row_tmo
t neo_tmo_ 8901260123456789012 310260 neo_lao_/na/gsm/tmo/tmo
t neo_lgu_ 8982050000000000000 45005 neo_lao_/korea/skt/commerci
t neo_lgu_ - 45008 neo_lao_/korea/kt/commerci
t neo_lgu_ 8939100012345678901 22210 neo_lao_/korea/row/commerci
t neo_att_ 8901410000000000000 310410 neo_lao_/na/gsm/att/att
t neo_vzw - 311480 neo_vzw/na/verizon/hvolte
[ $fail = 0 ] && echo "all choose cases pass"
exit $fail
