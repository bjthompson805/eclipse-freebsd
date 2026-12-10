#pragma D option quiet
fbt::agx_m5_compute_plan:entry /arg5 >= 2 && !done[arg5]/
{
	done[arg5] = 1;
	self->pol = (uint64_t *)arg6; self->ctl = (uint64_t *)arg7; self->n = arg5;
	printf("n=%d core_masks[0]=%x clusters=%d nominal=%d prio=%d\n", arg5, *(uint32_t *)arg0, arg1, arg2, arg3);
	this->p = (struct agx_render_program *)arg4;
	printf(" p0 st%d th%d tg%d prim%d sec%d link%d minp%d aux%d ib%d ms%d task%d\n", this->p->stage, this->p->threads, this->p->threadgroup_bytes, this->p->primary_bytes, this->p->secondary_bytes, this->p->linked_bytes, this->p->minimum_primary_bytes, this->p->auxiliary_count, this->p->imageblock_bytes, this->p->multisample_bytes, this->p->task);
	this->p = (struct agx_render_program *)(arg4 + sizeof(struct agx_render_program));
	printf(" p1 st%d th%d tg%d prim%d sec%d link%d minp%d aux%d\n", this->p->stage, this->p->threads, this->p->threadgroup_bytes, this->p->primary_bytes, this->p->secondary_bytes, this->p->linked_bytes, this->p->minimum_primary_bytes, this->p->auxiliary_count);
}
fbt::agx_m5_compute_plan:entry /arg5 == 5 && done[5] == 1/
{
	done[5] = 2;
	this->b = arg4;
	this->p = (struct agx_render_program *)(this->b + 2 * sizeof(struct agx_render_program));
	printf(" p2 th%d tg%d prim%d sec%d aux%d\n", this->p->threads, this->p->threadgroup_bytes, this->p->primary_bytes, this->p->secondary_bytes, this->p->auxiliary_count);
	this->p = (struct agx_render_program *)(this->b + 3 * sizeof(struct agx_render_program));
	printf(" p3 th%d tg%d prim%d sec%d aux%d\n", this->p->threads, this->p->threadgroup_bytes, this->p->primary_bytes, this->p->secondary_bytes, this->p->auxiliary_count);
	this->p = (struct agx_render_program *)(this->b + 4 * sizeof(struct agx_render_program));
	printf(" p4 th%d tg%d prim%d sec%d aux%d\n", this->p->threads, this->p->threadgroup_bytes, this->p->primary_bytes, this->p->secondary_bytes, this->p->auxiliary_count);
}
fbt::agx_m5_compute_plan:return /self->pol/ { printf(" n=%d ret %d policy %x control %x\n", self->n, arg1, *self->pol, *self->ctl); self->pol = 0; }
tick-3s { exit(0); }
