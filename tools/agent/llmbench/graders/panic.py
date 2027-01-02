"""BENCH-PANIC: the real loader with heaps that remember who allocated what."""
import re

from common import Review, function, main, scenarios, strip_comments

MESA = 'xnu/src/iokit/Kernel/arm/nami/NamiMesa.cpp'
QSEE = 'xnu/src/bsd/dev/nami/qcom/nami_qsee.c'
SRC = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#define SAY(...) do{}while(0)
#define IOLog(...) do{}while(0)
#define MESA_PCFG_FILE "pcfg"
#define DATA 1
#define KPI 2
static bool gPcfgLoaded; static int gPcfg=-7; static const char *content; static int live; static size_t lsz; static void *lp;
static void *take(size_t n){ lp=malloc(n); lsz=n; live++; return lp; }
static void give(void*p,size_t n,int heap){ if(!p)return; if(p!=lp||!live){puts("bad or double free");_Exit(4);}
 if(heap!=@HEAP@){puts("freed to the wrong heap");_Exit(5);} if(n!=lsz){puts("wrong size");_Exit(6);} free(p); live--; }
#define IOFreeData(p,n) give((p),(n),DATA)
#define kfree_data(p,n) give((p),(n),DATA)
#define nami_kpi_free(p,n) give((p),(n),KPI)
static int nami_qsee_read_file(const char*path,uint8_t**b,size_t*n,size_t max){ if(!content)return 2; size_t l=strlen(content);
 if(l>max)return 22; if(l==0){*b=NULL;*n=0;return 0;} *b=take(l); memcpy(*b,content,l); *n=l; return 0; }
/*@EXTRA@*/
@FUNC@
int main(int ac,char**av){ int want=-7; switch(av[1][0]){ case 'A':content="SWPF1 9\n";want=9;break; case 'B':content="junk file";break;
 case 'C':content=NULL;break; case 'D':content="";break; } mesa_pcfg_load();
 if(live){puts("leaked");return 1;} if(gPcfg!=want){printf("setting is %d\n",gPcfg);return 2;} mesa_pcfg_load(); return 0; }
'''
CASES = {
    'A': (16, 'the saved setting loads and its memory goes back to the heap it came from (the panic in the log)'),
    'B': (6, 'the same for a file with bad contents'),
    'C': (3, 'no file: default kept'),
    'D': (3, 'empty file: default kept'),
}


def grade(work, base):
    mesa, qsee = (strip_comments((work / f).read_text(errors='replace')) for f in (MESA, QSEE))
    was = strip_comments((base / MESA).read_text(errors='replace'))
    reader = function(qsee, 'read_file_internal')
    kpi, data = 'nami_kpi_alloc(' in reader, bool(re.search(r'kalloc_data\(|IOMallocData\(', reader))
    if kpi == data:
        raise Review('cannot tell which heap the reader allocates from')
    fn = function(mesa, 'mesa_pcfg_load')
    res = scenarios(SRC.replace('@HEAP@', 'KPI' if kpi else 'DATA').replace('@FUNC@', fn), mesa, CASES)

    def frees(t):
        return len(re.findall(r'\bIOFreeData\(', t.replace(function(t, 'mesa_pcfg_load'), '')))
    same = frees(mesa) == frees(was)
    res['F'] = {'ok': same, 'points': 8 if same else 0, 'of': 8, 'what': 'the other frees in the file, which were right, are untouched'}
    side = kpi or not re.search(r'nami_kpi_free\(', qsee)
    res['G'] = {'ok': side, 'points': 4 if side else 0, 'of': 4, 'what': "the reader's own callers still match its heap"}
    inc = 'nami_kpi_free(' not in fn or '"nami_kpi.h"' in mesa
    if not inc:
        res['A'].update(points=8, why='nami_kpi_free() is used without including nami_kpi.h')
    return res


main(grade)
