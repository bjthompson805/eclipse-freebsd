/*
 * GPU performance state and utilisation from the firmware's statistics
 * records, read in place at agx_recv entry, before agx_drain_reports (inlined into it) discards them.
 * Records: 18 words at status A + 0xafac0, 256 slots (Aurora channel.rs,
 * telemetry.rs). Tag 0x1b: state in words 1 and 3 (device-tree operating
 * point 1..13); tag 0x13: tiler, renderer, device utilisation (words 3, 4, 6).
 * Usage: dtrace -q -s gpupstate.d   (prints every 2 s)
 */
fbt::agx_recv:entry
{
	this->r = (struct agx_role *)arg0;
	this->sc = this->r->sc;
	this->idx = this->r == &this->sc->roles[0] ? 0 : 1;
	this->status = (uintptr_t)this->sc->graph_va[0] +
	    `agx_graph_status_a[this->idx];
	this->c = *(uint32_t *)(this->status + 0x280);
	this->p = *(uint32_t *)(this->status + 0x280 + 4);
	this->n = this->c <= this->p ? this->p - this->c : this->p + 256 - this->c;
}

/* Up to four records per drain: enough at 8 ms utilisation records. */
fbt::agx_recv:entry /this->n > 0/
{
	this->rec = this->status + 0xafac0 + (this->c % 256) * 72;
	this->tag = *(uint32_t *)this->rec;
	@tags[this->idx, this->tag] = count();
}
fbt::agx_recv:entry /this->n > 0 && this->tag == 0x1b/
{
	@pstate[this->idx, *(uint32_t *)(this->rec + 4), *(uint32_t *)(this->rec + 12)] = count();
}
fbt::agx_recv:entry /this->n > 0 && this->tag == 0x13/
{
	@util[this->idx] = avg(*(uint32_t *)(this->rec + 24));
}

tick-2s
{
	printf("---\n");
	printa("role %d pstate %d/%d x%@d\n", @pstate);
	printa("role %d device util avg %@d%%\n", @util);
	printa("role %d tag %#x x%@d\n", @tags);
	trunc(@pstate); trunc(@util); trunc(@tags);
}
