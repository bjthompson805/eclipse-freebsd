#pragma D option quiet
#pragma D option bufsize=8m
BEGIN { t0 = timestamp; }
fbt::agx_m5_compute_plan:entry
{
	this->p = (struct agx_render_program *)arg4;
	printf("%8d plan n=%d th=%d\n", (timestamp - t0) / 1000, arg5, this->p->threads);
}
fbt::agx_kick:entry { printf("%8d   kick q%d\n", (timestamp - t0) / 1000, ((struct agx_compute_queue *)arg1)->qid); }
fbt::agx_recovery_task:entry { printf("%8d RECOVERY\n", (timestamp - t0) / 1000); }
tick-1s { exit(0); }
