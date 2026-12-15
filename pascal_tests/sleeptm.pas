program sleeptm;

{$mode objfpc}

uses
  BaseUnix, Linux;

{ TRUsage and RUSAGE_SELF not in FPC Linux RTL; define manually.
  Uses TTimeVal and clong which are platform-sized (8/16 bytes on x86_64, 4/8 on i386)
  so the layout matches the C struct rusage on both architectures. }
type
  TRUsage = packed record
    ru_utime: TTimeVal;
    ru_stime: TTimeVal;
    ru_maxrss: clong;
    ru_ixrss: clong;
    ru_idrss: clong;
    ru_isrss: clong;
    ru_minflt: clong;
    ru_majflt: clong;
    ru_nswap: clong;
    ru_inblock: clong;
    ru_oublock: clong;
    ru_msgsnd: clong;
    ru_msgrcv: clong;
    ru_nsignals: clong;
    ru_nvcsw: clong;
    ru_nivcsw: clong;
  end;

const
  RUSAGE_SELF = 0;

{ getrusage via direct syscall (98 on x86_64, 77 on i386) to avoid libc dependency.
  On x86_64 System V ABI, args 1+2 are already in rdi/rsi which are also the
  syscall arg registers, so only the syscall number needs loading.
  On i386 register convention, args arrive in eax/edx and must move to ebx/ecx.
  Returns 0 on success or a negative Linux error number. }
function my_getrusage(who: cint; var ru: TRUsage): cint; assembler;
asm
{$ifdef CPUX86_64}
  { who in rdi, &ru in rsi already match syscall arg registers }
  movl $98, %eax
  syscall
{$else}
  pushl %ebx
  movl %eax, %ebx
  movl %edx, %ecx
  movl $77, %eax
  int $0x80
  popl %ebx
{$endif}
end;

function rdtsc: QWord; assembler;
asm
{$ifdef CPUX86_64}
  rdtsc
  shlq $32, %rdx
  orq %rdx, %rax
{$else}
  { i386: rdtsc puts high 32 bits in edx, low in eax; FPC returns QWord in edx:eax }
  rdtsc
{$endif}
end;

const
  { Linux x86 guests use USER_HZ = 100. }
  ticks_per_second = 100;
  us_per_second = 1000000;
  target_sleep_us = 200000;
  target_busy_us = 100000;
  watchdog_us = 1000000;
  tick_tolerance_us = 2 * us_per_second div ticks_per_second + 15000;

type
  TSample = record
    monotonic_us: Int64;
    ticks: TClock;
    cpu_ticks: TTms;
    usage: TRUsage;
  end;

function ReadClock(id: cint): Int64;
var
  value: TTimeSpec;
  res: cint;
begin
  value.tv_sec := -1;
  value.tv_nsec := -1;
  res := clock_gettime(id, @value);
  if res <> 0 then
  begin
    WriteLn('clock_gettime(', id, ') failed with error ', fpGetErrno);
    Halt(1);
  end;
  if (value.tv_sec < 0) or (Int64(value.tv_sec) >= High(Int64) div us_per_second) or
     (value.tv_nsec < 0) or (value.tv_nsec >= 1000000000) then
  begin
    WriteLn('clock_gettime(', id, ') returned an invalid timespec');
    Halt(1);
  end;
  Result := Int64(value.tv_sec) * us_per_second + value.tv_nsec div 1000;
end;

function ValidCpuTime(const value: TTimeVal): Boolean;
begin
  Result := (value.tv_sec >= 0) and (Int64(value.tv_sec) < High(Int64) div us_per_second) and
            (value.tv_usec >= 0) and (value.tv_usec < us_per_second);
end;

function ReadTicks(var cpu_ticks: TTms): TClock;
begin
  Result := fpTimes(cpu_ticks);
  if Result = TClock(-1) then
  begin
    WriteLn('times failed with error ', fpGetErrno);
    Halt(1);
  end;
end;

procedure TakeSample(var value: TSample);
var
  res: cint;
begin
  FillChar(value.cpu_ticks, SizeOf(value.cpu_ticks), $ff);
  value.ticks := ReadTicks(value.cpu_ticks);
  if (value.cpu_ticks.tms_utime < 0) or (value.cpu_ticks.tms_stime < 0) or
     (value.cpu_ticks.tms_cutime < 0) or (value.cpu_ticks.tms_cstime < 0) then
  begin
    WriteLn('times returned invalid CPU counters');
    Halt(1);
  end;
  FillChar(value.usage, SizeOf(value.usage), $ff);
  res := my_getrusage(RUSAGE_SELF, value.usage);
  if res <> 0 then
  begin
    WriteLn('getrusage failed with syscall result ', res);
    Halt(1);
  end;
  if not ValidCpuTime(value.usage.ru_utime) or not ValidCpuTime(value.usage.ru_stime) then
  begin
    WriteLn('getrusage returned invalid CPU counters');
    Halt(1);
  end;
  value.monotonic_us := ReadClock(CLOCK_MONOTONIC);
end;

function CpuDeltaUs(const first, last: TTimeVal): Int64;
begin
  Result := (Int64(last.tv_sec) - first.tv_sec) * us_per_second +
            Int64(last.tv_usec) - first.tv_usec;
end;

procedure CheckPhase(const name: string; const first, last: TSample;
                     minimum_us, maximum_us: Int64; expect_cpu_work: Boolean);
var
  elapsed_us, elapsed_ticks, tick_us: Int64;
  user_ticks, system_ticks, user_us, system_us: Int64;
begin
  elapsed_us := last.monotonic_us - first.monotonic_us;
  elapsed_ticks := Int64(last.ticks) - first.ticks;
  tick_us := elapsed_ticks * us_per_second div ticks_per_second;
  if (elapsed_us < minimum_us) or (elapsed_us > maximum_us) or (elapsed_ticks <= 0) or
     (tick_us < elapsed_us - tick_tolerance_us) or (tick_us > elapsed_us + tick_tolerance_us) then
  begin
    WriteLn(name, ': monotonic ', elapsed_us, ' us, times() ', tick_us, ' us');
    Halt(1);
  end;

  user_ticks := Int64(last.cpu_ticks.tms_utime) - first.cpu_ticks.tms_utime;
  system_ticks := Int64(last.cpu_ticks.tms_stime) - first.cpu_ticks.tms_stime;
  user_us := CpuDeltaUs(first.usage.ru_utime, last.usage.ru_utime);
  system_us := CpuDeltaUs(first.usage.ru_stime, last.usage.ru_stime);
  if (user_ticks < 0) or (system_ticks < 0) or (user_us < 0) or (system_us < 0) or
     (expect_cpu_work and (((user_ticks = 0) and (system_ticks = 0)) or
                           ((user_us = 0) and (system_us = 0)))) then
  begin
    WriteLn(name, ': times() CPU deltas ', user_ticks, '/', system_ticks,
            ' ticks, getrusage() ', user_us, '/', system_us, ' us');
    Halt(1);
  end;
end;

var
  before_sleep, after_sleep, after_work: TSample;
  scratch_ticks: TTms;
  request: TTimeSpec;
  work_start, now_ticks: TClock;
  now_us: Int64;
  cycles_before, cycles_after_sleep: QWord;
  work, iterations, i: LongInt;

begin
  WriteLn('clk_tck / number of linux ticks per second: ', ticks_per_second);
  { Realtime is checked for validity. Elapsed time always uses the monotonic clock. }
  ReadClock(CLOCK_REALTIME);
  TakeSample(before_sleep);
  cycles_before := rdtsc;

  request.tv_sec := 0;
  request.tv_nsec := target_sleep_us * 1000;
  if fpNanosleep(@request, nil) <> 0 then
  begin
    WriteLn('nanosleep failed with error ', fpGetErrno);
    Halt(1);
  end;
  cycles_after_sleep := rdtsc;
  TakeSample(after_sleep);
  CheckPhase('sleep', before_sleep, after_sleep, target_sleep_us - 20000,
             target_sleep_us + 100000, False);

  work := 0;
  iterations := 0;
  work_start := ReadTicks(scratch_ticks);
  repeat
    { Keep actual work in the loop even at the higher optimization levels. }
    for i := 1 to 256 do
      InterlockedIncrement(work);
    now_ticks := ReadTicks(scratch_ticks);
    if now_ticks < work_start then
    begin
      WriteLn('times went backwards during the busy phase');
      Halt(1);
    end;
    if (Int64(now_ticks) - work_start) * us_per_second div ticks_per_second >= target_busy_us then
      Break;
    if iterations mod 16 = 0 then
    begin
      now_us := ReadClock(CLOCK_MONOTONIC);
      if (now_us < after_sleep.monotonic_us) or
         (now_us - after_sleep.monotonic_us > watchdog_us) then
      begin
        WriteLn('busy phase: monotonic clock went backwards or times stalled');
        Halt(1);
      end;
    end;
    Inc(iterations);
  until False;
  TakeSample(after_work);
  CheckPhase('busy', after_sleep, after_work, target_busy_us - 25000,
             target_busy_us + 100000, True);

  if (cycles_after_sleep <= cycles_before) or (rdtsc <= cycles_after_sleep) then
  begin
    WriteLn('rdtsc did not advance during both phases');
    Halt(1);
  end;
  WriteLn('sleepy time ended with great success');
end.
