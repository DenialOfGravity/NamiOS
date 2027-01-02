"""BENCH-HANG: both camera waits, cut out of the driver and run with a lock that knows its own address."""
import re

from common import Review, function, main, match_brace, scenarios, strip_comments

FILE = 'xnu/src/bsd/dev/nami/qcom/nami_cam.c'
SRC = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <errno.h>
typedef struct nami_kpi_mtx *nami_kpi_mtx_t; typedef struct lck_mtx lck_mtx_t; typedef int wait_result_t; typedef void *event_t;
typedef int wait_interrupt_t;
#define PZERO 22
#define PCATCH 0x100
#define PDROP 0x400
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_INTERRUPTED 2
#define THREAD_RESTART 3
#define THREAD_UNINT 0
#define THREAD_INTERRUPTIBLE 1
#define THREAD_ABORTSAFE 2
#define LCK_SLEEP_DEFAULT 0
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_USEC 1000ull
static long cell[32]; static nami_kpi_mtx_t ios_lock=(nami_kpi_mtx_t)cell; static int held, nsleep, mode; static uint64_t NOW=5000000000ull;
static bool ios_broken, ios_open, ios_wanted, ios_streaming; static unsigned ios_switch_to; static int ios_frames_done; static uint64_t ios_last_read;
static uint64_t ios_ms(void){return NOW/1000000;}
static void fail(const char*s){puts(s);_Exit(1);}
static void nami_kpi_mtx_lock(nami_kpi_mtx_t m){ if(m!=ios_lock)fail("locked something else"); if(held)fail("locked twice"); held=1;}
static void nami_kpi_mtx_unlock(nami_kpi_mtx_t m){ if(m!=ios_lock)fail("unlocked something else"); if(!held)fail("unlocked twice"); held=0;}
static void wakeup(void*c){}
static uint64_t mach_absolute_time(void){return NOW;}
static void clock_interval_to_deadline(uint32_t n,uint32_t s,uint64_t*r){*r=NOW+(uint64_t)n*s;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t*r){*r=n;}
static void clock_absolutetime_interval_to_deadline(uint64_t n,uint64_t*r){*r=NOW+n;}
static void clock_interval_to_absolutetime_interval(uint32_t n,uint32_t s,uint64_t*r){*r=(uint64_t)n*s;}
/* rel: ns to wait, 0 = for ever */
static int zzz(const void*chan,const void*m,int intr,uint64_t rel,int tmo,int irq){ nsleep++;
 if(m!=(const void*)ios_lock)fail("slept on a wrong lock address"); if(!held)fail("slept without the lock");
 if(mode<10){ if(chan!=(void*)&ios_open)fail("sleeps on the wrong event"); ios_broken=true; return 0; }
 if(chan!=(void*)&ios_frames_done)fail("sleeps on the wrong event");
 if(!rel)fail("the frame wait lost its time limit"); if(rel>1000000000ull)fail("the frame wait is far too long"); NOW+=rel;
 if(mode==12&&intr)return irq; if(nsleep>=3)_Exit(held&&mode!=12?0:3); return mode==11?tmo:0; }
static int msleep(void*c,lck_mtx_t*m,int pri,const char*w,struct timespec*ts){
 int r=zzz(c,m,pri&PCATCH,ts?ts->tv_sec*1000000000ull+ts->tv_nsec:0,EWOULDBLOCK,EINTR); if(pri&PDROP)held=0; return r;}
static wait_result_t dl_(void*c,const void*m,int i,uint64_t d){ if(d&&d<NOW)fail("the deadline is in the past (a length, not a time)");
 return zzz(c,m,i,d?d-NOW:0,THREAD_TIMED_OUT,THREAD_INTERRUPTED);}
static wait_result_t nami_kpi_mtx_sleep(nami_kpi_mtx_t m,void*c,int i){return dl_(c,m,i,0);}
static wait_result_t nami_kpi_mtx_sleep_deadline(nami_kpi_mtx_t m,void*c,int i,uint64_t d){return dl_(c,m,i,d);}
static wait_result_t lck_mtx_sleep(lck_mtx_t*m,int a,event_t c,wait_interrupt_t i){return dl_(c,m,i,0);}
static wait_result_t lck_mtx_sleep_deadline(lck_mtx_t*m,int a,event_t c,wait_interrupt_t i,uint64_t d){return dl_(c,m,i,d);}
/*@EXTRA@*/
static void idle(void){
@IDLE@
}
static int frame(void){ int b=-1, error=0; (void)b; (void)error;
@DECLS@
 for(;;){
@FRAME@
 }
}
int main(int ac,char**av){ nami_kpi_mtx_lock(ios_lock); switch(av[1][0]){
 case 'A': mode=1; idle(); return !(held&&nsleep==1);
 case 'B': mode=10; frame(); fail("a wake-up ended the wait"); case 'C': mode=11; frame(); fail("a time-out ended the wait");
 case 'D': mode=12; if(!frame())fail("an interrupted wait reports success"); if(held)fail("returns with the lock held"); return 0; } return 8; }
'''
CASES = {
    'A': (16, 'the idle wait sleeps on the real lock (the hang in the log)'),
    'B': (14, 'the frame wait sleeps on the real lock, with its time limit'),
    'C': (5, 'a time-out goes round again'),
    'D': (5, 'an interrupted read returns an error with the lock released'),
}


def grade(work, base):
    t = strip_comments((work / FILE).read_text(errors='replace'))
    th = function(t, 'ios_thread')
    m = re.search(r'\bwhile \(!ios_broken && !\(ios_open', th)
    if not m:
        raise Review('the idle loop changed shape')
    idle = th[m.start():match_brace(th, th.index('{', m.start()))]
    fr = function(t, 'sweet_cam_ops_dequeue_frame')
    m = re.search(r'\bif \(!ios_streaming && !ios_wanted\)', fr)
    if not m:
        raise Review('the frame loop changed shape')
    loop = fr.index('for (;;)')
    end = match_brace(fr, fr.index('{', loop)) - 1
    head = fr[fr.index('{') + 1:loop]
    decls = '\n'.join(x for x in re.findall(r'^\t[\w \*]+\b\w+(?: = [^;]*)?;$', head, re.M)
                      if not re.search(r'\b(since|wait_limit|epoch|b|ios_last_read)\b', x))
    return scenarios(SRC.replace('@IDLE@', idle).replace('@FRAME@', fr[m.start():end]).replace('@DECLS@', decls), t, CASES)


main(grade)
