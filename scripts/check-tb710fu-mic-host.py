"""Compile the real microphone sequencer and HAL callback with simulated hardware.
Run from the device repo root with Python 3 and a sanitizer-capable C compiler. No hardware is accessed.
"""
from pathlib import Path
from tempfile import TemporaryDirectory
from subprocess import run
import os
inc=Path('package/Tb710fuAudio').resolve()
def test(name, code):
    with TemporaryDirectory() as tmp:
        src=Path(tmp)/(name+'.c')
        src.write_text(code)
        exe=src.with_suffix('')
        run([os.getenv('CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-O1',
             '-fsanitize=address,undefined','-I',str(inc),str(src),'-lm','-o',str(exe)],check=True)
        run([str(exe)],check=True)

hw=(inc/'Tb710fuMicHw.c').read_text()
begin=hw.index('static inline uint32_t mmio_rd(')
end=hw.index('static inline void mmio_rmw(')
mock=r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum {GPIO=1,LPI,VA,TX,BUS};
enum {OK,NO_FRAME,WRONG_SLAVE,WRONG_RSP,WRONG_VARIANT,STUCK_WRITE,NO_SWITCH,CMD_FAULT,INVALID_MMIO};
static unsigned fault,reply,bank,regfile[6][0x20000],swr[65536],writes,reset_count,reset_seq[4],initial;
static void wait_us(uint32_t u) { (void)u; }
static uint32_t mmio_rd(uintptr_t base,uint32_t off){
    assert(base<=BUS && off/4u<0x20000 && !(off%4));
    if(base==BUS) switch(off){
        case 0: return fault==INVALID_MMIO ? UINT32_MAX : 0x02000000;
        case 0x5064: return fault!=NO_FRAME;
        case 0x1090: return 4;
        case 0x538: return fault==WRONG_SLAVE ? 0x1234 : 0x01170220;
        case 0x53c: return 0xe;
        case 0x104c: return bank;
        case 0x5050: return (1u<<16) | ((writes && fault==STUCK_WRITE)?0x100:0);
        case 0x5040: return reply;
        case 0x5000: return fault==CMD_FAULT ? 0x80 : 0;
    }
    return regfile[base][off/4];
}
static void mmio_wr(uintptr_t base,uint32_t off,uint32_t v){
    assert(base<=BUS && off/4u<0x20000 && !(off%4));
    regfile[base][off/4]=v;
    if(base==TX && off==8) {assert(reset_count<4);reset_seq[reset_count++]=v&3;}
    if(base!=BUS) return;
    unsigned reg=v&65535, id=(v>>16)&15;
    if(off==0x5024) reply=(((fault==WRONG_RSP)?0:id)<<8) | swr[reg];
    if(off!=0x5020) return;
    writes++;
    if(((v>>20)&15)==15){
        assert(id==15 && (v>>24)==15);
        assert(reg==(initial?0x60:0x70));
        if(fault!=NO_SWITCH) bank=1-initial;
    } else swr[reg]=v>>24;
}
'''
tail=r'''
int main(void) {
    for(initial=0;initial<2;initial++) for(fault=0;fault<=INVALID_MMIO;fault++) {
        memset(regfile,0,sizeof regfile); memset(swr,0,sizeof swr);
        reset_count=writes=0; bank=initial;
        regfile[LPI][0xa000/4]=0x12345678;
        swr[0x34b0]=fault==WRONG_VARIANT?0:10;
        Tb710fuMicHwStatus st={0};
        int rc=tb710fu_mic_hw_init(GPIO,LPI,VA,TX,BUS,wait_us,&st);
        assert(regfile[LPI][0xa000/4]==0x12345678 && regfile[LPI][0xe000/4]==0x806);
        assert((regfile[VA][0x80/4]&2) && reset_count==3 && reset_seq[0]==2 && reset_seq[1]==3 && reset_seq[2]==1);
        if(fault){
            assert(rc<0 && st.stage<7);
            if(fault!=STUCK_WRITE && fault!=NO_SWITCH) assert(!writes);
        }else{
            assert(!rc && st.stage==7 && bank!=initial && st.variant==5);
            assert(swr[0x3410]==0x55 && swr[0x3127]==25);
            assert(regfile[BUS][(0x1228+0x40*bank)/4]==1);
            assert(swr[0x120+16*bank]==3 && swr[0x128+16*bank]==1);
        }
    }
    puts("PASS 18 SoundWire scenarios: both banks, missing frame, wrong device, stale responses, FIFO failure, bank timeout");
}
'''
test('soundwire',hw[:begin]+mock+hw[end:]+tail)
hal=Path('hal/Tb710fuAudioPlugIn.c').read_text()
callback=hal[hal.index('static OSStatus DoIOOperation('):]
callback=callback[:callback.index('\n}')+2]
test('hal_io',r'''
#include "Tb710fuAudioAbi.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
typedef int OSStatus, AudioServerPlugInDriverRef, AudioObjectID, AudioServerPlugInIOCycleInfo;
typedef uint32_t UInt32;
typedef float Float32;
enum {kAudioHardwareNoError=0,kAudioServerPlugInIOOperationReadInput=1,kAudioServerPlugInIOOperationWriteMix=2};
#define kChannels 2u
#define kChunkFrames TB710FU_AUDIO_PERIOD_FRAMES
static uint32_t gStagingChunk,gStagingFrames,gCapChunk,gCapFrames,starts,plays;
static int gCapActive,refuse;
static Tb710fuAudioSharedHeader *gShared;
static uint8_t *gChunksBase;
static int callScalar1(unsigned op,unsigned arg){
    if(op==kTb710fuAudioStart){assert(arg==2);starts++;return 1;}
    if(op==kTb710fuAudioCommitPlayback){plays++; return 1;}
    assert(op==kTb710fuAudioFetchCapture && arg==gShared->fetched%4);
    if(refuse) return 0;
    gShared->fetched++; return 1;
}
''' + callback + r'''
#define IO(op,n) DoIOOperation(0,0,0,1,op,n,NULL,buf,NULL)
int main(void){
    float buf[2048]={1};
    int16_t data[TB710FU_AUDIO_SHARED_BYTES]={0};
    Tb710fuAudioSharedHeader header={0};
    IO(1,1);assert(!buf[0]);
    gShared=&header;gChunksBase=(uint8_t *)data;
    IO(2,480);assert(plays==1 && !starts);
    IO(1,10);assert(starts==1 && !buf[0]);
    int16_t *cap=data+TB710FU_AUDIO_SHARED_BYTES/2;
    for(unsigned i=0;i<960;i++)cap[i]=(i%2)?-16384:16384;
    header.captured=1;
    IO(1,128);assert(buf[0]==0.5 && buf[1]==-0.5 && gCapFrames==128 && !header.fetched);
    refuse=1;IO(1,400);assert(buf[703]==-0.5 && !buf[704] && gCapFrames==480 && !header.fetched);
    refuse=0;IO(1,100);assert(!buf[0] && !gCapFrames && header.fetched==1 && starts==1);
    header.captured=3; IO(1,960);assert(header.fetched==3 && !gCapFrames);
    puts("PASS HAL: lazy capture, underrun, stereo, partial periods, retry without replay, two periods");
}
''')
