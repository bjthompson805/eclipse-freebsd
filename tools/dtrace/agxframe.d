/*
 * Per-command GPU time for one second of frames. Renders retire in order on
 * the pair, so render k ran from max(its publish, render k-1's completion)
 * to its completion; computes run synchronously inside
 * apple_agx_submit_compute. Groups by pass size and samples; also reports
 * the time the pair sat empty (no render published and not retired).
 * Usage: dtrace -s agxframe.d
 */
#pragma D option quiet
#pragma D option bufsize=16m
#pragma D option dynvarsize=16m

uint64_t sub[int];
string key[int];
int head, tail;
uint64_t last_done, idle_from;

BEGIN { head = 0; tail = 0; last_done = 0; idle_from = timestamp; }

fbt::apple_agx_submit_render_async:entry
{
	this->p = (const struct agx_render_pass *)arg2;
	sub[tail] = timestamp;
	key[tail] = strjoin(strjoin(lltostr(this->p->width), "x"),
	    strjoin(lltostr(this->p->height), strjoin(" s", lltostr(1 << this->p->samples_log2))));
	if (head == tail)
		@idle = sum(timestamp - idle_from);
	tail++;
}

fbt::agx_job_render_step_done:entry, fbt::agx_job_render_done:entry
/head < tail/
{
	this->start = sub[head] > last_done ? sub[head] : last_done;
	@rt[key[head]] = sum(timestamp - this->start);
	@rn[key[head]] = count();
	@rall = sum(timestamp - this->start);
	@rq = quantize((timestamp - this->start) / 1000);
	last_done = timestamp;
	head++;
	idle_from = timestamp;
}

fbt::apple_agx_submit_compute:entry { self->c = timestamp; }
fbt::apple_agx_submit_compute:return /self->c/
{
	@ct = sum(timestamp - self->c); @cn = count();
	@cq = quantize((timestamp - self->c) / 1000);
	self->c = 0;
}

tick-1s
{
	normalize(@rt, 1000); normalize(@rall, 1000000); normalize(@ct, 1000000);
	normalize(@idle, 1000000);
	printf("render pass size, total us, count (1 s):\n");
	printa("  %-20s %@10d us %@6d\n", @rt, @rn);
	printa("renders total %@d ms; ", @rall);
	printa("pair empty %@d ms; ", @idle);
	printa("compute %@d ms ", @ct); printa("in %@d calls\n", @cn);
	printf("render us:"); printa(@rq);
	printf("compute us:"); printa(@cq);
	exit(0);
}
