/*
 * kevent-out.d: the kevents darwin.ko hands back to a Darwin program (in
 * FreeBSD's form, before dk_copyout translates them) and the changes it
 * takes in (dk_in), for one program by name.
 *
 *   dtrace -qs kevent-out.d audiotest
 */

fbt:darwin:dk_copyout:entry
/execname == $$1/
{
	this->k = (struct kevent *)arg1;
	this->n = arg2;
}

fbt:darwin:dk_copyout:entry
/execname == $$1 && this->n > 0/
{
	printf("%d out ident %x filter %d flags %x fflags %x data %d udata %p\n",
	    tid, this->k[0].ident, this->k[0].filter, this->k[0].flags,
	    this->k[0].fflags, this->k[0].data, this->k[0].udata);
}

fbt:darwin:dk_copyout:entry
/execname == $$1 && this->n > 1/
{
	printf("%d out ident %x filter %d flags %x fflags %x data %d udata %p\n",
	    tid, this->k[1].ident, this->k[1].filter, this->k[1].flags,
	    this->k[1].fflags, this->k[1].data, this->k[1].udata);
}

fbt:darwin:dk_copyout:entry
/execname == $$1 && this->n > 2/
{
	printf("%d out (%d more)\n", tid, this->n - 2);
}

fbt:darwin:dk_in:entry
/execname == $$1/
{
	/* dk_in(kev, ident, filter, flags, fflags, data, udata, ext, next) */
	printf("%d in  ident %x filter %d flags %x fflags %x udata %p\n",
	    tid, arg1, (int16_t)arg2, (uint16_t)arg3, (uint32_t)arg4, arg6);
}
