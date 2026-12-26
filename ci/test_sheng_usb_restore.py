"""Fault-inject PS5169 writes in the staged DWC3 driver, without accessing hardware."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def extract(src, signature):
    start=src.index(signature)
    return src[start:src.index('\n}',start)+2]+'\n'

stub=r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define REQUIRE(x) do {if(!(x)) {printf("FAIL %d: %s\n",__LINE__,#x); exit(50);}} while(0)
struct Map {void release(){}};
struct Region {Map* map; volatile uint32_t *va;};
struct GeniI2c {uint8_t data;};
struct GeniIo {int rd,wr; uint32_t* va;};
enum { GENI_CLK_CFG=0x100, GENI_SCL_COUNTERS=0x104, i2cRead=1,i2cWrite=2 };
static Map mem;
static uint32_t regs[0x60000/4], scratch[8], tlmmRegs[0x30000/4], seRegs[0x4000/4];
Region gGcc={&mem,regs}, gScratch={&mem,scratch}, gRetimerSe={};
GeniI2c gRetimerBus;
volatile uint32_t native_usb_stats[54];
bool gSuperSpeed, gRetimerReady, gRetimerPowered, gDpModeActive, gUsbSsDisabled;
bool gUsbHostOnly, gRetimerConfiguredHost,failQmp,failOrientation;
uint16_t gRetimerId;
uint8_t gRetimerMode = 0xffu;
int gPhyMuxLock=1, locks=0;
int nwrite, failedAt, written[64], value[64], starts, orientReads;
bool mapRegion(Region& r, uint32_t addr, uint32_t){
  if(addr==0xf100000) {if(failOrientation)return false;r={&mem,tlmmRegs};orientReads++;return true;}
  if(addr==0xa80000) {r={&mem,seRegs};return true;}
  return false;
}
void IOSleep(int){}
void barrier(){}
bool failVote;
bool sm8550_gcc_update32(volatile uint32_t*,uint32_t,uint32_t){return !failVote;}
int geni_i2c_prepare(GeniI2c*,const GeniIo*,int,uint32_t*){return 0;}
int geni_i2c_start_read(GeniI2c* b,uint8_t reg){b->data=reg==0xac ? 0x69 : 0x51;return 0;}
bool i2cFinish(GeniI2c*,volatile uint32_t*){return true;}
bool retimerWrite(GeniI2c*,volatile uint32_t*,uint8_t reg,uint8_t val){
    REQUIRE(++nwrite<64); written[nwrite]=reg;value[nwrite]=val;
    if(reg==0x9d && val==0x80)starts++;
    return nwrite!=failedAt;
}
bool qmpInit(bool){return !failQmp;}
void IOLockLock(int){REQUIRE(locks++==0);}
void IOLockUnlock(int){REQUIRE(--locks==0);}
"""
signatures=['void selectUtmiClock(', 'void selectPipeClock(', 'bool retimerSetGpio7Locked(',
            'bool retimerWriteConfigTableLocked(', 'bool retimerEnsureReadyLocked(',
            'bool retimerApplyModeLocked(', 'bool retimerInit(', 'bool configureUsb3Locked(',
            'bool superSpeedInit(', 'void followOrientation(']
tests=r"""
constexpr int orient=(11*0x1000+4)/4, gpio7=(7*0x1000+4)/4;
void fresh(bool reverse=false){
    gSuperSpeed=gRetimerReady=gRetimerPowered=gDpModeActive=gUsbSsDisabled=false;
    gRetimerMode=0xff; gRetimerSe={}; gRetimerId=0; tlmmRegs[orient]=reverse;
    starts=failedAt=nwrite=0; scratch[2]=0;
    // actual bringUp speed selection
    @BOOT@
}
void disconnect(){
    nwrite=failedAt=0;
    REQUIRE(retimerApplyModeLocked(0,false,false)); REQUIRE(!gRetimerPowered && !gRetimerMode);
    nwrite=starts=0;
}
int main(){
    int total=0,ignored=0,skipped=0,unready=0,cold=0,changed=0;
    for (int rev=0;rev<2;rev++){
        bool reverse=rev!=0;
        failVote=true;fresh(reverse);
        REQUIRE(!gSuperSpeed && !gRetimerPowered && !tlmmRegs[gpio7] && !nwrite && (scratch[2]&9)==9);
        failVote=false;followOrientation(false);
        REQUIRE(gSuperSpeed && gRetimerPowered && gRetimerMode==1 && !(scratch[2]&9));
        gUsbHostOnly=true;fresh(reverse);REQUIRE(gRetimerConfiguredHost && nwrite==31 && written[4]!=4);
        gUsbHostOnly=false;
        fresh(reverse);
        REQUIRE(gSuperSpeed && gRetimerReady && gRetimerMode==1 && gRetimerPowered);
        int num=nwrite;
        REQUIRE(num==32 && written[4]==4 && value[4]==0x44);
        REQUIRE((native_usb_stats[32]>>16)==7 && scratch[2]==0);
        nwrite=0; followOrientation(false); REQUIRE(nwrite==0 && gSuperSpeed);
        followOrientation(true);
        REQUIRE(gRetimerConfiguredHost && nwrite==num-1 && written[4]!=4);
        nwrite=0;followOrientation(true);REQUIRE(!nwrite);
        followOrientation(false);
        REQUIRE(!gRetimerConfiguredHost && nwrite==num && written[4]==4 && value[4]==0x44);
        nwrite=0;failOrientation=true;followOrientation(false);
        REQUIRE(!gSuperSpeed && !nwrite && (scratch[2]&9)==9);
        failOrientation=false;failQmp=true;followOrientation(false);
        REQUIRE(!gSuperSpeed && !gRetimerPowered && !gRetimerMode && (scratch[2]&9)==9);
        nwrite=0;failQmp=false;followOrientation(false);
        REQUIRE(gSuperSpeed && gRetimerPowered && gRetimerMode==1 && !(scratch[2]&9));
        disconnect(); followOrientation(false); REQUIRE(nwrite==num && gSuperSpeed && gRetimerMode==1);
        disconnect(); gDpModeActive=true;followOrientation(false); REQUIRE(!nwrite && gSuperSpeed);
        gDpModeActive=false;gUsbSsDisabled=true;followOrientation(false); REQUIRE(!nwrite);
        for(int i=1;i<=num;i++){
            // cold start, checked via bringUp mirror, must already fall back on both versions
            fresh(reverse);gRetimerSe={};gRetimerReady=gRetimerPowered=false;gRetimerMode=0xff;nwrite=0;failedAt=i;
            @BOOT@
            REQUIRE(!gSuperSpeed && (scratch[2]&9)==9);
            if(gRetimerPowered || tlmmRegs[gpio7] || gRetimerMode!=0)cold++;
            fresh(reverse);disconnect();failedAt=i;tlmmRegs[orient]=!reverse;
            followOrientation(false); REQUIRE(!gSuperSpeed && (scratch[2]&9)==9 && !locks);
            if(gRetimerPowered || tlmmRegs[gpio7] || gRetimerMode!=0)changed++;
            fresh(reverse);disconnect();failedAt=i; followOrientation(false); total++;
            REQUIRE(nwrite==i && !locks && native_usb_stats[32]>>16==8);
            if(gSuperSpeed || (scratch[2]&9)!=9) ignored++;
            if(gRetimerPowered || tlmmRegs[gpio7]!=0 || gRetimerMode!=0)unready++;
            int failedReg=written[i];
            // A retry must be reachable from an actual cable event.
            failedAt=0;nwrite=starts=0;
            followOrientation(false);
            REQUIRE(gSuperSpeed && !(scratch[2]&9) && !locks);
            if(starts!=1 || nwrite!=num || !gRetimerPowered || gRetimerMode!=1)skipped++;
            if(i==4 && !reverse)printf("same orientation failed reg=0x%02x SS=%d UTMI=%d retry writes=%d, expected=%d\n",failedReg,gSuperSpeed,(scratch[2]&9)==9,nwrite,num);
        }
    }
    printf("%d failures/path, inconsistent reset/power cold=%d reversed=%d same=%d, "
           "SS not downgraded=%d incomplete retries=%d\n",total,cold,changed,unready,ignored,skipped);
    return cold||changed||ignored||unready||skipped ? 1:0;
}
"""

def main(source):
    original = source.read_text(encoding="utf-8")
    begin = original.index("    gSuperSpeed = !gUsbSsDisabled && superSpeedInit(gUsbHostOnly);",
                           original.index("bool bringUp()"))
    boot = original[begin:original.index("    stage(8);", begin)]
    body = stub + "".join(extract(original, sig) for sig in signatures) + tests.replace("@BOOT@", boot)
    with tempfile.TemporaryDirectory(prefix="sheng-ps5169-") as tmp:
        cpp, exe = Path(tmp) / "restore.cpp", Path(tmp) / "restore.exe"
        cpp.write_text(body, encoding="utf-8")
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                        cpp, "-o", exe], check=True, cwd=tmp)
        subprocess.run([exe], check=True, timeout=15, cwd=tmp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--top", type=Path, required=True)
    main(parser.parse_args().top / "device/drivers/QcomDwc3/QcomDwc3.cpp")
