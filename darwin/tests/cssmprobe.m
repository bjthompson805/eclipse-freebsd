/*
 * cssmprobe: the CSSM/MDS steps CSSM_ModuleLoad and securityd's loadCssm
 * go through, one at a time, with each result.
 */
#include <Security/Security.h>
#include <Security/mds.h>
#include <bootstrap_priv.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <stdlib.h>

static void *m_malloc(CSSM_SIZE n, void *r) { (void)r; return malloc(n); }
static void m_free(void *p, void *r) { (void)r; free(p); }
static void *m_realloc(void *p, CSSM_SIZE n, void *r) { (void)r; return realloc(p, n); }
static void *m_calloc(uint32 c, CSSM_SIZE n, void *r) { (void)r; return calloc(c, n); }

int
main(void)
{
	CSSM_MEMORY_FUNCS mem = { m_malloc, m_free, m_realloc, m_calloc, NULL };
	CSSM_VERSION vers = { 2, 0 };
	CSSM_GUID caller = { 0xFADE, 0, 0, { 1, 2, 3, 4, 5, 6, 7, 0 } };
	CSSM_PVC_MODE pvc = CSSM_PVC_NONE;
	MDS_FUNCS funcs;
	MDS_HANDLE mds = 0;
	MDS_DB_HANDLE db = { 0, 0 };
	CSSM_RETURN r;

	{
		mach_port_t sp = MACH_PORT_NULL;
		kern_return_t kr;

		kr = bootstrap_look_up2(bootstrap_port, "com.apple.SecurityServer",
		    &sp, 0, 0);
		printf("look_up2(SecurityServer): 0x%x, port 0x%x\n", kr, sp);
		kr = bootstrap_look_up2(bootstrap_port, "com.apple.SecurityServer",
		    &sp, 0, BOOTSTRAP_PRIVILEGED_SERVER);
		printf("look_up2(SecurityServer, PRIVILEGED_SERVER): 0x%x (%s)\n",
		    kr, bootstrap_strerror(kr));
	}
	r = MDS_Initialize(&caller, &mem, &funcs, &mds);
	printf("MDS_Initialize: 0x%x (%d), handle %ld\n", r, (int)r, (long)mds);
	if (r == CSSM_OK) {
		db.DLHandle = mds;
		r = funcs.DbOpen(mds, MDS_CDSA_DIRECTORY_NAME, NULL,
		    CSSM_DB_ACCESS_READ, NULL, NULL, &db.DBHandle);
		printf("DbOpen(%s): 0x%x (%d)\n", MDS_CDSA_DIRECTORY_NAME, r,
		    (int)r);
	}
	r = CSSM_Init(&vers, CSSM_PRIVILEGE_SCOPE_NONE, &caller,
	    CSSM_KEY_HIERARCHY_NONE, &pvc, NULL);
	printf("CSSM_Init: 0x%x (%d)\n", r, (int)r);
	r = CSSM_ModuleLoad(&gGuidAppleCSP, CSSM_KEY_HIERARCHY_NONE, NULL,
	    NULL);
	printf("CSSM_ModuleLoad(AppleCSP): 0x%x (%d)\n", r, (int)r);
	return (0);
}
