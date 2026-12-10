#!/usr/sbin/dtrace -qs
/*
 * Darwin process faults: signal, fault address, pc, lr (darwin.ko debugging).
 * sudo dtrace -qs darwin-fault.d
 */
fbt::trapsignal:entry
/curthread->td_proc->p_sysent->sv_flags % 256 == 200/
{
	printf("%s[%d]: sig %d code %d addr %p pc %p lr %p sp %p x0 %p\n",
	    execname, pid, args[1]->ksi_info.si_signo, args[1]->ksi_info.si_code,
	    args[1]->ksi_info.si_addr, curthread->td_frame->tf_elr,
	    curthread->td_frame->tf_lr, curthread->td_frame->tf_sp,
	    curthread->td_frame->tf_x[0]);
}
