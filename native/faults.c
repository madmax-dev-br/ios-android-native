// A fault in guest code ends the guest run with a report (signal, pc, image offset, the unresolved symbol when the
// address is in a guard region) instead of killing the Android app. Faults outside guest threads go to the
// previous handler (debuggerd / ART's sigchain).
#define _GNU_SOURCE
#include "runtime.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

static struct sigaction old_sa[32];
static int installed;

static const char *signame(int s) {
  switch (s) { case SIGSEGV: return "SIGSEGV"; case SIGBUS: return "SIGBUS"; case SIGILL: return "SIGILL";
    case SIGTRAP: return "SIGTRAP"; case SIGFPE: return "SIGFPE"; case SIGSYS: return "SIGSYS"; default: return "signal"; }
}

static void handler(int sig, siginfo_t *si, void *uc_) {
  guest_run *r = g_current_run;
  ucontext_t *uc = uc_;
  if (!r) {   // not ours: give it back to the previous handler
    struct sigaction *o = &old_sa[sig];
    if (o->sa_flags & SA_SIGINFO) { if (o->sa_sigaction) { o->sa_sigaction(sig, si, uc_); return; } }
    else if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) { o->sa_handler(sig); return; }
    signal(sig, SIG_DFL); return;   // re-executes the faulting instruction with the default action
  }
  uintptr_t pc = uc->uc_mcontext.pc, addr = (uintptr_t)si->si_addr;
  const char *missing = macho_missing_name_for(addr);
  char where[160] = "";
  macho_image *img = macho_image_at((void *)pc);
  if (img) snprintf(where, sizeof where, " (%s %s+0x%lx)", img->is_main ? "app" : img->short_name, "__TEXT", (unsigned long)(pc - (uintptr_t)img->header));
  else {   // a host routine faulted: name the guest caller from lr when there is one
    uintptr_t lr = uc->uc_mcontext.regs[30]; macho_image *li = macho_image_at((void *)lr);
    if (li) snprintf(where, sizeof where, " (in the runtime, called from %s __TEXT+0x%lx)", li->is_main ? "app" : li->short_name, (unsigned long)(lr - (uintptr_t)li->header));
  }
  if (missing) {
    if (pc == addr)
      snprintf(r->reason, sizeof r->reason, "called unresolved symbol %s (not implemented in this runtime)", missing);
    else
      snprintf(r->reason, sizeof r->reason, "read unresolved data symbol %s at pc 0x%lx%s", missing, (unsigned long)pc, where);
  } else if (sig == SIGTRAP || (sig == SIGILL && ((*(uint32_t *)pc) & 0xffe0001f) == 0xd4200000)) {
    uint32_t insn = *(uint32_t *)pc;
    snprintf(r->reason, sizeof r->reason, "%s: brk #0x%x at pc 0x%lx%s (trap: __builtin_trap / Swift runtime failure)",
             signame(sig), (insn >> 5) & 0xffff, (unsigned long)pc, where);
  } else {
    snprintf(r->reason, sizeof r->reason, "%s at pc 0x%lx%s, fault address 0x%lx, lr 0x%lx",
             signame(sig), (unsigned long)pc, where, (unsigned long)addr, (unsigned long)uc->uc_mcontext.regs[30]);
  }
  r->exit_code = 128 + sig; r->exited = 2;
  siglongjmp(r->exit_jmp, 2);
}

void faults_install(void) {
  if (installed) return;
  installed = 1;
  int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS };
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigemptyset(&sa.sa_mask);
  for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, &old_sa[sigs[i]]);
}
