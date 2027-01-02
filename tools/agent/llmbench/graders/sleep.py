"""BENCH-SLEEP: the driver's real HTC/WMI queue and watchdog code, run through stalls that are real and stalls that are not."""
import re

from common import Review, function, main, match_brace, scenarios

FILE = 'xnu/src/bsd/dev/nami/qcom/nami_wlan.c'
HEAD = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define WLOG(...) do{}while(0)
static uint64_t T = 1000; static uint64_t now_ms(void){return T;}
static uint64_t wmi_tx_wait_ms, ce_tx_stuck_ms; static int wmi_ready=1, sw_recover_req; static uint32_t sw_wd_wmi_tmo;
static const char *sw_recover_reason; static int nsent;
static int ce_send(uint32_t c,const void*d,uint32_t l,uint32_t x){nsent++;return 0;}
'''
TAIL = r'''
static void htt_rx(const uint8_t*p,uint32_t l){}
static int wd(void){ uint64_t now=now_ms(); sw_recover_req=0;
 @WATCHDOG@
 return sw_recover_req!=0; }
static void credit(uint8_t eid,uint8_t n){ uint8_t m[12]={0}; struct htc_hdr h={0}; h.eid=7; h.flags=HTC_FLAG_TRAILER; h.len=4;
 h.trailer=4; memcpy(m,&h,8); m[8]=1;m[9]=2;m[10]=eid;m[11]=n; htc_rx(2,m,12);}
static void burst(int n){uint32_t c=1; while(n--) if(htc_wmi_send(&c,4)){puts("send failed");_Exit(7);}}
int main(int ac,char**av){ wmi_eid=1; ep[1].credit_flow=1; ep[1].credits=1; ep[1].ul=3; int s=av[1][0];
 if(s=='A'||s=='B'){ burst(3); for(int i=0;i<3;i++){T+=5;credit(1,1);} if(nsent!=3){puts("queue not drained");return 9;}
  T+= s=='A'?23000:3600000; burst(3); T+=21; if(wd()){puts("false alarm");return 1;} return 0; }
 if(s=='C'){ burst(3); T+=10500; if(!wd()){puts("real stall missed");return 1;} return 0; }
 if(s=='D'){ burst(3); for(int i=0;i<11;i++){T+=1000;credit(2,1);} if(!wd()){puts("real stall missed");return 1;} return 0; }
 if(s=='E'){ burst(3); T+=9000; credit(1,1); T+=2000; if(wd()){puts("false alarm while moving");return 1;} return 0; }
 return 8; }
'''
CASES = {
    'A': (12, 'no false alarm: a new burst 23 s after the queue emptied (the failure in the log)'),
    'B': (8, 'no false alarm: a new burst an hour later'),
    'C': (10, 'a real 10 s stall is still caught'),
    'D': (10, 'a real stall is still caught while other endpoints get credits'),
    'E': (0, 'extra: a slow queue that still moves is not called a stall'),
}


def grade(work, base):
    t = (work / FILE).read_text(errors='replace')
    a, b = t.find('#define HTC_MSG_READY'), t.find('/* ---- WMI (TLV) ---- */')
    if a < 0 or b < a:
        raise Review('the HTC section moved')
    rx = function(t, 'wmi_rx')
    cut = re.search(r'\tmemcpy\(&id, d, 4\);', rx)
    if not cut:
        raise Review('wmi_rx() changed')
    rx = rx[:cut.start()] + '(void)id;}\n'
    say = t.find('WMI credit stall')
    if say < 0:
        raise Review('the watchdog is gone')
    start = t.rfind('\n\t\t\tif (', 0, say) + 1
    wd = t[start:match_brace(t, t.index('{', start))]
    tmo = re.search(r'^#define SW_WMI_TMO_MS.*$', t, re.M)
    return scenarios(HEAD + (tmo.group(0) if tmo else '') + '\n/*@EXTRA@*/\n' + t[a:b] + rx + TAIL.replace('@WATCHDOG@', wd), t, CASES)


main(grade)
