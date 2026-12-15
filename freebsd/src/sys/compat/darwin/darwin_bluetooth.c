/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOBluetoothHCIController, for the Apple root's bluetoothd.
 *
 * On a Mac the IOBluetoothFamily kext publishes it over the controller's
 * transport, and bluetoothd's MacUserClient (its "HIDShim": the path that
 * hands Bluetooth HID devices to the kernel's HID drivers) waits for it,
 * with no timeout, before its stack opens any HCI transport: until it
 * shows up nothing answers CoreBluetooth, and every client waits too
 * (IOBluetooth's shim coordinator, the first-boot Language Chooser).
 *
 * The Apple root's Bluetooth is virtual: the host keeps its controller,
 * bluetoothd runs Apple's own simulated controller (BT_HCI_TRANSPORT=VIRT,
 * which the darwin rc.d service sets through compat.darwin.apple_env), and
 * the host's devices come in through darwin.ko's HID and audio paths, as
 * a VM's do.  So this controller carries no HID traffic, and its user
 * client only lets MacUserClient set up, as bluetoothd 2701.7.2 does:
 *   - IOServiceOpen, connect type 0;
 *   - IOConnectMapMemory64 types 0xfe and 0xff (shared buffers for HID
 *     reports): zeroed memory, never written here;
 *   - IOConnectSetNotificationPort type 0x7554 ('uT'): kept by mach.ko,
 *     never sent to;
 *   - traps 0-2 (reset, power up, power down), 6 (low power off), 7 (HID
 *     fast path), 8-12 (heartbeat and the rest): succeed;
 *   - struct method 0 (0x74 bytes in) and any other: darwin_iokit.c's
 *     stub (succeed, logged once).
 * New traps and memory types are logged once.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/proc.h>
#include <sys/rwlock.h>

#include <machine/atomic.h>

#include <vm/vm.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnBadArgument	((int)0xe00002c2)

/* the HID shim's shared buffers (memory types 0xfe, 0xff) */
#define	BT_SHMEM_TYPE0		0xfe
#define	BT_SHMEM_SIZE		(64 * 1024)

static struct darwin_iokit_stub darwin_bt_stub = {
	.cls = "IOBluetoothHCIUserClient",
};
static vm_object_t darwin_bt_obj[2];
static uint64_t darwin_bt_traps_seen;

static int
darwin_bt_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{

	if (type != 0)
		printf("darwin: IOBluetoothHCIController: pid %d (%s) opens "
		    "connect type %u\n", p->p_pid, p->p_comm, type);
	*privp = (void *)(uintptr_t)type;
	return (kIOReturnSuccess);
}

static void
darwin_bt_close(void *priv __unused)
{
}

static int
darwin_bt_method(void *priv, struct iokit_call *c)
{

	return (darwin_iokit_stub_method(&darwin_bt_stub,
	    (uint32_t)(uintptr_t)priv, c));
}

static int
darwin_bt_memory(void *priv __unused, uint32_t type, vm_object_t *objp,
    uint64_t *sizep, int *protp __unused)
{
	vm_object_t obj;

	if (type != BT_SHMEM_TYPE0 && type != BT_SHMEM_TYPE0 + 1) {
		printf("darwin: IOBluetoothHCIController: pid %d: memory type "
		    "%#x\n", curproc->p_pid, type);
		return (kIOReturnBadArgument);
	}
	obj = darwin_bt_obj[type - BT_SHMEM_TYPE0];
	vm_object_reference(obj);
	*objp = obj;
	*sizep = BT_SHMEM_SIZE;
	return (kIOReturnSuccess);
}

static int
darwin_bt_trap(void *priv __unused, uint32_t index, const uint64_t *args)
{
	uint64_t bit = index < 64 ? 1ULL << index : 0;

	if (bit == 0 || (atomic_fetchadd_64(&darwin_bt_traps_seen, 0) &
	    bit) == 0) {
		atomic_set_64(&darwin_bt_traps_seen, bit);
		printf("darwin: IOBluetoothHCIController: pid %d (%s) trap %u "
		    "(%#jx)\n", curproc->p_pid, curproc->p_comm, index,
		    (uintmax_t)args[0]);
	}
	return (kIOReturnSuccess);
}

static const struct iokit_uc_ops darwin_bt_ops = {
	.open = darwin_bt_open,
	.close = darwin_bt_close,
	.method = darwin_bt_method,
	.memory = darwin_bt_memory,
	.trap = darwin_bt_trap,
};

/* IOBluetoothHCIController under res (IOResources). */
void
darwin_bluetooth_init(struct iokit_object *res)
{
	struct iokit_object *e;
	int i;

	for (i = 0; i < 2; i++)
		darwin_bt_obj[i] = vm_pager_allocate(OBJT_SWAP, NULL,
		    BT_SHMEM_SIZE, VM_PROT_DEFAULT, 0, NULL);
	darwin_bt_traps_seen = 0;
	e = iokit_entry_create(ENTRY_CLASSES("IOBluetoothHCIController"),
	    "IOBluetoothHCIController");
	iokit_entry_set_userclient(e, darwin_bt_stub.cls, &darwin_bt_ops,
	    NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}

/* After iokit_registry_reset has closed the connections. */
void
darwin_bluetooth_fini(void)
{
	int i;

	for (i = 0; i < 2; i++)
		if (darwin_bt_obj[i] != NULL) {
			vm_object_deallocate(darwin_bt_obj[i]);
			darwin_bt_obj[i] = NULL;
		}
}
