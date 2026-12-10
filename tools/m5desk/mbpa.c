/* Print the physical address and size of the kernel message buffer (root). */
#include <sys/types.h>
#include <sys/msgbuf.h>
#include <machine/vmparam.h>
#include <fcntl.h>
#include <kvm.h>
#include <limits.h>
#include <nlist.h>
#include <stdio.h>
#include <err.h>
int
main(void)
{
	struct nlist nl[] = { { .n_name = "msgbufp" }, { .n_name = "dmap_phys_base" }, { .n_name = NULL } };
	char errbuf[_POSIX2_LINE_MAX];
	struct msgbuf *mbp, mb;
	unsigned long dpb;
	kvm_t *kd = kvm_openfiles(NULL, "/dev/mem", NULL, O_RDONLY, errbuf);

	if (kd == NULL) errx(1, "%s", errbuf);
	if (kvm_nlist(kd, nl) != 0) errx(1, "nlist");
	kvm_read(kd, nl[0].n_value, &mbp, sizeof(mbp));
	kvm_read(kd, nl[1].n_value, &dpb, sizeof(dpb));
	kvm_read(kd, (unsigned long)mbp, &mb, sizeof(mb));
	printf("msgbufp va %p hdr_pa %#lx buf_va %p buf_pa %#lx size %u magic %#x\n",
	    mbp, (unsigned long)mbp - DMAP_MIN_ADDRESS + dpb, mb.msg_ptr,
	    (unsigned long)mb.msg_ptr - DMAP_MIN_ADDRESS + dpb, mb.msg_size, mb.msg_magic);
	return 0;
}
