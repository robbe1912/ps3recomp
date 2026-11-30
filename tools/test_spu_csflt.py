"""Authored spu_csflt check: the production header against the current implementation; no game input.
Compiles scripts/fixtures/spu_csflt.c with the production spu_helpers.h. The fixture holds the
current implementation copied verbatim and compares all 128 result bits and the MXCSR after each
call: in a held scope, in a scope without the held mode, outside a scope, and outside a scope with
a live SPU mode, in every host rounding mode with FTZ and DAZ on and off. It then rejects mutants
of the new path (private header copies)."""
import argparse,hashlib,json,os,shutil,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def main():
 if os.name=='nt' and not (os.environ.get('INCLUDE') and os.environ.get('LIB')):
  raise SystemExit('Run this check in the compiler environment of scripts/project.py: INCLUDE and LIB are not set')
 ap=argparse.ArgumentParser(description=__doc__,formatter_class=argparse.RawDescriptionHelpFormatter)
 ap.add_argument('--compiler',default=os.environ.get('MV_CLANG') or os.environ.get('CC') or ('clang-cl' if os.name=='nt' else 'cc'))
 ap.add_argument('--quick',action='store_true',help='main run: the four scales 0, 5, 155 and 255 at WIDTH in every environment, and fewer random inputs (WIDTH 32 is the complete sweep at each scale)')
 ap.add_argument('--width',type=int,default=32,help='width of the exhaustive sweeps: every magnitude below 2^width (default 32, every int32 value; without --quick the complete sweep runs at the scales 155 and 255)')
 a=ap.parse_args()
 cc=shutil.which(a.compiler) or a.compiler;msvc=Path(cc).name.lower() in ('cl','cl.exe','clang-cl','clang-cl.exe')
 out=ROOT/'temp/checks/spu-csflt';shutil.rmtree(out,ignore_errors=True);out.mkdir(parents=True)
 sdk=ROOT;spu=ROOT/'runtime/spu';fixture=spu/'tests/test_spu_csflt.c';records=[]
 def run(cmd,expected=0,arguments=()):
  cmd=list(map(str,cmd if isinstance(cmd,list) else [cmd]))+list(arguments)
  r=subprocess.run(cmd,cwd=ROOT,capture_output=True,text=True,errors='replace',timeout=3600)
  records.append(dict(command=cmd,returncode=r.returncode,stdout=r.stdout,stderr=r.stderr));(out/'commands.json').write_text(json.dumps(records,indent=2),encoding='utf8')
  assert r.returncode==expected,(cmd,r.returncode,r.stdout[-2000:],r.stderr[-2000:]);return r
 def build(name,extra_include=None):
  exe=out/(name+('.exe' if os.name=='nt' else ''));inc=([str(extra_include)] if extra_include else [])+[str(sdk),str(sdk/'include'),str(spu)]
  if msvc:cmd=[cc,'/nologo','/std:c17','/O2','/UNDEBUG','/D_CRT_SECURE_NO_WARNINGS',*['/I'+x for x in inc],fixture,spu/'spu_float_simd.c','/Fe'+str(exe),'/Fo'+str(out)+os.sep]
  else:cmd=[cc,'-std=c17','-O2','-fno-strict-aliasing','-ffp-contract=off','-UNDEBUG',*['-I'+x for x in inc],fixture,spu/'spu_float_simd.c','-lm','-o',exe]
  run(cmd);return exe
 def summary(r):
  line=r.stdout.strip().splitlines()[-1];return dict(part.split('=') for part in line.split())
 # 1. The production header against the current implementation.
 result=summary(run(build('spu_csflt'),arguments=('quick',str(a.width)) if a.quick else (str(a.width),)));assert result['failures']=='0',result
 # 2. Mutants of the new path, each in a private header copy: every one must give a value or MXCSR mismatch.
 guard='spu_sf_csr_is_spu(csr) && g_spu_sf_simd_scope && (unsigned)i8 < 256u'
 tie='_mm_and_si128(_mm_cmpeq_epi32(%s, %s), _mm_cmpeq_epi32(_mm_and_si128(%s, one), one))'
 step2='_mm_or_si128(_mm_cmpgt_epi32(rem, half), '+tie%('rem','half','sig')+')'
 result_sum='_mm_sub_epi32(_mm_add_epi32(_mm_slli_epi32(e1, 23), sig), increment)'
 carry='_mm_cmpeq_epi32(_mm_sub_epi32(sig, increment), _mm_set1_epi32(0x1000000))'
 under='__m128i under = _mm_cmpgt_epi32(one, e);'
 inf='__m128i inf = _mm_or_si128(away, _mm_set1_epi32(rc == 0u ? -1 : 0));'
 mutants=[
  ('wrong-scale-bias',[('i8 - 155, g_spu_sf_host_csr)','i8 - 154, g_spu_sf_host_csr)')]),
  ('wrong-sign',[('const __m128i sign = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u));','const __m128i sign = _mm_set1_epi32(0);')]),
  ('no-flush',[('__m128i under_value = csr & 0x8000u ? sign :','__m128i under_value = csr & 0x80000000u ? sign :')]),
  ('truncate-instead-of-round',[(result_sum,'_mm_add_epi32(_mm_slli_epi32(e1, 23), sig)'),('q = _mm_sub_epi32(q, add);','q = q; (void)add;')]),
  ('nearest-ties-away',[(tie%('rem','half','sig'),'_mm_cmpeq_epi32(rem, half)')]),
  ('nearest-ties-down',[(step2,'_mm_cmpgt_epi32(rem, half)')]),
  ('directed-modes-toward-zero',[('increment = _mm_and_si128(away, _mm_cmpgt_epi32(rem, zero));','increment = zero;')]),
  ('directed-away-sign-flipped',[('_mm_set1_epi32(rc == 2u ? -1 : 0))','_mm_set1_epi32(rc == 1u ? -1 : 0))')]),
  ('exponent-bias',[('_mm_set1_epi32(k + 126))','_mm_set1_epi32(k + 125))')]),
  ('no-carry',[(carry,'zero')]),
  ('denormal-grid-off-by-one',[('const int d = -149 - k;','const int d = -150 - k;')]),
  ('denormal-ties-away',[(tie%('rest','dhalf','q'),'_mm_cmpeq_epi32(rest, dhalf)')]),
  ('denormal-directed-toward-zero',[(': _mm_and_si128(away, _mm_cmpgt_epi32(rest, zero));',': zero;')]),
  ('flush-ignores-exponent',[(under,'__m128i under = _mm_cmpgt_epi32(m, zero);')]),
  ('flush-ignores-carry',[(under,'__m128i under = _mm_cmpgt_epi32(_mm_set1_epi32(2), e);')]),
  ('overflow-saturates',[(inf,'__m128i inf = away;')]),
  ('overflow-infinity',[(inf,'__m128i inf = _mm_or_si128(away, _mm_set1_epi32(-1));')]),
  ('overflow-threshold',[('_mm_cmpgt_epi32(e, _mm_set1_epi32(254));','_mm_cmpgt_epi32(e, _mm_set1_epi32(255));')]),
  ('no-overflow-block',[('if (k > 95) {','if (k > 101) {')]),
  ('no-denormal-block',[('if (k < -126) {','if (k < -127) {')]),
  ('zero-word-value',[('return _mm_andnot_si128(_mm_cmpeq_epi32(x, zero), r);','return r;')]),
  ('magnitude-without-negation',[('const __m128i m = _mm_sub_epi32(_mm_xor_si128(x, mask), mask);','const __m128i m = _mm_xor_si128(x, mask);')]),
  ('dropped-half-bit-lost',[('_mm_set1_epi32(0xFF));','_mm_set1_epi32(0x7F));')]),
  ('lane-halves-swapped',[('_mm_castsi128_ps(_mm_srli_epi64(bits, 21)), _mm_castsi128_ps(_mm_srli_epi64(bits_high, 21))','_mm_castsi128_ps(_mm_srli_epi64(bits_high, 21)), _mm_castsi128_ps(_mm_srli_epi64(bits, 21))')]),
  ('top-sign-not-masked',[('_mm_set1_epi32(0x7FF));','_mm_set1_epi32(0xFFF));')]),
  ('top-off-by-one',[('_mm_add_epi32(exponent, _mm_set1_epi32(-1023))','_mm_add_epi32(exponent, _mm_set1_epi32(-1022))')]),
  ('fast-path-outside-scope',[(guard,'spu_sf_csr_is_spu(csr) && (unsigned)i8 < 256u')]),
  ('fast-path-ignores-mxcsr',[(guard,'g_spu_sf_simd_scope && (unsigned)i8 < 256u')]),
  ('fast-path-uses-held-csr',[('i8 - 155, g_spu_sf_host_csr)','i8 - 155, _mm_getcsr())')]),
 ]
 header=(spu/'spu_helpers.h').read_text(encoding='utf8');rejected={}
 for name,replacements in mutants:
  text=header
  for old,new in replacements:
   assert text.count(old)==1,(name,old,text.count(old));text=text.replace(old,new)
  private=out/(name+'-sources');private.mkdir();(private/'spu_helpers.h').write_text(text,encoding='utf8')
  bad=summary(run(build(name,private),expected=1,arguments=('quick','20')));assert int(bad['value_mismatches'])+int(bad['mxcsr_mismatches'])>0,(name,bad);rejected[name]=bad['failures']
 print(json.dumps(dict(passed=True,result=result,rejected_mutants=rejected,game_launched=False,source_sha256={str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in [spu/'spu_helpers.h',fixture]}),indent=2))
 print('Evidence:',out)
if __name__=='__main__':main()
