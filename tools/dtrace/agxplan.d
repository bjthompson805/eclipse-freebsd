#pragma D option quiet
fbt::agx_m5_compute_plan:entry
{
	this->p = (struct agx_render_program *)arg4;
	self->in = 1;
	self->n = arg5; self->th = this->p->threads; self->tg = this->p->threadgroup_bytes;
	self->pr = this->p->primary_bytes; self->se = this->p->secondary_bytes;
	self->li = this->p->linked_bytes; self->au = this->p->auxiliary_count;
}
fbt::agx_m5_compute_plan:return /self->in/
{
	@plans[self->n, self->th, self->tg, self->pr, self->se, self->li, self->au, arg1] = count();
	lth = self->th; ltg = self->tg; lpr = self->pr; lse = self->se;
	self->in = 0;
}
fbt::agx_kick:entry { @k["kicks"] = count(); }
fbt::agx_recovery_task:entry { @k["recoveries"] = count(); @blame[lth, ltg, lpr, lse] = count(); }
tick-15s {
	printf("n threads tg_bytes primary secondary linked aux ret count\n");
	printa("%d %d %d %d %d %d %d %d %@d\n", @plans);
	printa("%s %@d\n", @k);
	printf("last plan before recovery (threads tg primary secondary):\n");
	printa("%d %d %d %d %@d\n", @blame);
	exit(0);
}
