#include <linux/export.h>

#define GLOBAL(name)	\
	.globl name;	\
	name:

	.section ".init.data","aw"

GLOBAL(modsign_certificate_list)
	.incbin "signing_key.x509"
GLOBAL(modsign_certificate_list_end)

GLOBAL(tool_certificate_list)
	.incbin "tools_key.pub"
GLOBAL(tool_certificate_list_end)
