"""Execute SHLD/SHRD and check every architecturally defined result/flag bit."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]


def program(mode):
    lines=['#include <stdint.h>\n#include <stdio.h>\nint main(void){']
    cases=0
    for width in ([16,32] if mode==32 else [16,32,64]):
        mask=(1<<width)-1
        values=[(0,0),(1,0),(mask,mask),(1<<(width-1),1),(mask>>1,mask),(0,1<<(width-1))]
        for right in (False,True):
            op='shrd' if right else 'shld'
            for raw in sorted(set([0,1,2,width-1,width,32,33,64,65,255])):
                count=raw&(63 if width==64 else 31)
                if count>width:continue  # flags/result are architecturally undefined
                for original,source in values:
                    for form in ('register','alias','memory'):
                        src=original if form=='alias' else source
                        for seed in (2,0x8d7):
                            if count==0:
                                result=original;flags=seed;defined=0x8d5
                            else:
                                result=((original>>count)|(src<<(width-count)))&mask if right else ((original<<count)|(src>>(width-count)))&mask
                                carry=(original>>(count-1 if right else width-count))&1
                                flags=carry | ((bin(result&255).count('1')%2==0)<<2) | ((result==0)<<6) | (((result>>(width-1))&1)<<7)
                                defined=0xc5
                                if count==1:
                                    flags|=(((original^result)>>(width-1))&1)<<11;defined|=0x800
                            for immediate in (False,True):
                                cases+=1
                                mod={16:'w',32:'k',64:'q'}[width];suffix={16:'w',32:'l',64:'q'}[width]
                                destination='%[value]' if form=='memory' else '%'+mod+'[value]'
                                source_operand=destination if form=='alias' else '%'+mod+'[source]'
                                shift=op+suffix+' '+('$'+str(raw) if immediate else '%%cl')+', '+source_operand+', '+destination
                                stack_suffix='l' if mode==32 else 'q'
                                asm='push'+stack_suffix+' %[seed]; popf'+stack_suffix+'; '+shift+'; pushf'+stack_suffix+'; pop'+stack_suffix+' %[flags]'
                                constraint='+m' if form=='memory' else '+a'
                                lines.append('{uint'+str(width)+'_t value='+str(original)+'ULL,source='+str(src)+'ULL;unsigned long flags;')
                                lines.append('asm volatile("'+asm+'" : [value]"'+constraint+'"(value),[flags]"=m"(flags) : [source]"d"(source),[seed]"r"((unsigned long)'+str(seed)+'),"c"('+str(raw)+') : "cc","memory");')
                                lines.append('if(value!='+str(result)+'ULL || (flags&'+str(defined)+')!='+str(flags&defined)+'){fprintf(stderr,"'+op+' '+str(width)+' '+form+' '+('imm' if immediate else 'cl')+' count '+str(raw)+' case '+str(cases)+' failed: value %llx flags %lx\\n",(unsigned long long)value,flags);return 1;}}')
    lines.append('puts("double shifts: '+str(cases)+' cases passed");return 0;}')
    return '\n'.join(lines),cases


class DoubleShiftTests(unittest.TestCase):
    def check_mode(self,mode):
        name='x32os' if mode==32 else 'x64os'
        target='i686-buildroot-linux-gnu' if mode==32 else 'x86_64-buildroot-linux-gnu'
        host='x86-i686' if mode==32 else 'x86-64'
        suffix='-gcc-14.3.0-macos' if platform.system()=='Darwin' else None
        prefix=Path(os.environ.get(name.upper()+'_TOOLCHAIN',str(ROOT/'toolchains'/(host+suffix if suffix else target+'-linux'))))
        compiler=prefix/'bin'/(target+'-gcc')
        emulator=Path(os.environ.get('X86_SHIFT_EMULATOR_'+str(mode),str(ROOT/name)))
        if not compiler.is_file() or not emulator.is_file():self.skipTest('Build '+name+' and install its test toolchain')
        with tempfile.TemporaryDirectory(prefix='x86-double-shift-') as temp:
            cwd=Path(temp);source=cwd/'shift.c';binary=cwd/'shift.elf';text,count=program(mode);source.write_text(text)
            p=subprocess.run([str(compiler),'-O1','-static','-std=gnu11',str(source),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(p.returncode,0,p.stdout+p.stderr)
            programs=[str(emulator)]
            qemu='qemu-i386' if mode==32 else 'qemu-x86_64'
            if shutil.which(qemu):programs.append(qemu)
            for executable in programs:
                p=subprocess.run([executable,str(binary)],cwd=cwd,capture_output=True,text=True,timeout=120)
                self.assertEqual(p.returncode,0,executable+': '+p.stdout+p.stderr)
                self.assertIn('double shifts: '+str(count)+' cases passed',p.stdout)

    def test_x32_flags_counts_aliasing_and_memory(self):
        self.check_mode(32)

    def test_x64_flags_counts_aliasing_and_memory(self):
        self.check_mode(64)


if __name__=='__main__':unittest.main()
