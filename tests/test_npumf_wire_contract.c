/* Offline wire/profile comparison only. No ioctl/socket/device calls. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../experimental/mfv3-zero-copy/strict-source/npufg_proto.h"
#include "../experimental/mfv3-zero-copy/strict-source/daemon/open_cdsp_uapi.h"

_Static_assert(sizeof(struct open_cdsp_npumf_req)==624,"NPUMF layout");
_Static_assert(offsetof(struct open_cdsp_npumf_req,flags)==32,"flags position");
_Static_assert(offsetof(struct open_cdsp_npumf_req,stages)==40,"stages position");
_Static_assert(offsetof(struct open_cdsp_npumf_req,usecs)==552,"result time position");
_Static_assert(offsetof(struct open_cdsp_npumf_req,phases)==560,"result phases position");
_Static_assert(_IOC_NR(OPEN_CDSP_IOC_NPUMF)==16,"ioctl ordinal");
_Static_assert(_IOC_SIZE(OPEN_CDSP_IOC_NPUMF)==624,"ioctl payload");
_Static_assert(NPUFG_MF2_IN_BYTES==1114112 && NPUFG_MF3_OUT_BYTES==518400,"tensor payload");

int main(int argc,char **argv)
{
    if(argc!=2) return 2;
    int32_t stages[128];
    FILE *f=fopen(argv[1],"rb");
    assert(f && fread(stages,1,sizeof(stages),f)==sizeof(stages) && fgetc(f)==EOF);
    fclose(f);
    unsigned total=0;
    for(unsigned i=0;i<8;i++) {
        const int32_t *s=stages+16*i;
        const int widths[8]={240,120,60,60,30,60,120,240};
        const int heights[8]={136,68,34,34,17,34,68,136};
        assert(s[0]>=0 && (unsigned)s[0]==total && s[1]>0 &&
               s[2]==widths[i] && s[3]==heights[i] && s[4]>0 && s[4]<=4);
        total+=(unsigned)s[1];
    }
    assert(total==1993728 && stages[5*16+5]>=10);
    // Compare the known source call patterns with synthetic handles, not real IO.
    struct open_cdsp_npumf_req stock={0};
    stock.input_handle=9;stock.input_len=NPUFG_MF2_IN_BYTES;
    stock.weights_handle=10;stock.weights_len=total;
    stock.output_handle=11;stock.output_len=NPUFG_MF3_OUT_BYTES;
    stock.scratch_handle=12;stock.scratch_len=8u*1024u*1024u;
    stock.flags=1; // stock first warmup, prime
    memcpy(stock.stages,stages,sizeof(stock.stages));
    struct open_cdsp_npumf_req direct={
        .input_handle=9,.input_len=NPUFG_MF2_IN_BYTES,
        .weights_handle=10,.weights_len=1993728u,
        .output_handle=11,.output_len=NPUFG_MF3_OUT_BYTES,
        .scratch_handle=12,.scratch_len=8u*1024u*1024u,.flags=1,
    };
    memcpy(direct.stages,stages,sizeof(direct.stages));
    assert(!memcmp(&stock,&direct,sizeof(stock)));
    printf("Offline native UAPI: ioctl=0x%08lx size=%zu stage=%zu; stock/direct prime fields byte-identical\n",
           (unsigned long)OPEN_CDSP_IOC_NPUMF,sizeof(stock),offsetof(struct open_cdsp_npumf_req,stages));
}
