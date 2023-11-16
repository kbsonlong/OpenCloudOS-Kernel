/*
*	Process Type Helper for Arm
*
*	Jasperwang, Tencent inc.
*/
#include <linux/of.h>
#include <linux/string.h>
#include <linux/processor-type.h>
#include <linux/dmi.h>
#include <asm/cputype.h>
#include <asm/smp.h>

#define MAGIC_NUM 0x5a5aa5a5

static unsigned int get_hw_cpu_count(void)
{
	unsigned int idx;
	static unsigned int hw_cpu_count;

	if (!!hw_cpu_count)
		return hw_cpu_count;
	for (idx = 0; idx < NR_CPUS; idx++) {
		if (cpu_logical_map(idx) != INVALID_HWID)
			hw_cpu_count++;
	}
	return hw_cpu_count;
}

unsigned int  is_phytium2000(void)
{
	return (((read_cpuid_id() & MIDR_CPU_MODEL_MASK) == MIDR_PHYTIUM_S2500)
		&& get_hw_cpu_count() <= 8);
}
EXPORT_SYMBOL(is_phytium2000);

unsigned int  is_phytium1500(void)
{
	return ((read_cpuid_id() & MIDR_CPU_MODEL_MASK) == MIDR_PHYTIUM_1500);
}
EXPORT_SYMBOL(is_phytium1500);

unsigned int  is_phytium_s2500(void)
{
	return (((read_cpuid_id() & MIDR_CPU_MODEL_MASK) == MIDR_PHYTIUM_S2500)
			&& get_hw_cpu_count() >= 64);
}
EXPORT_SYMBOL(is_phytium_s2500);

unsigned int is_phytium_2000plus(void)
{
	return ((read_cpuid_id() & MIDR_CPU_MODEL_MASK) == MIDR_PHYTIUM_2000PLUS);
}
EXPORT_SYMBOL(is_phytium_2000plus);

unsigned int is_phytium_s5000c(void)
{
	return ((read_cpuid_id() & MIDR_CPU_MODEL_MASK) == MIDR_PHYTIUM_S5000C);
}
EXPORT_SYMBOL(is_phytium_s5000c);

/* check huawei via dmi info
 * notice: only available after subsys initcall !
*/
unsigned int  is_huawei(void)
{
	static int huawei_cpu = MAGIC_NUM;

	if (unlikely(huawei_cpu == MAGIC_NUM))
		huawei_cpu = dmi_name_in_vendors("HUAWEI")
				|| dmi_name_in_vendors("Huawei");

	return huawei_cpu;
}
EXPORT_SYMBOL(is_huawei);

unsigned int  is_virtual(void)
{
	static int virtual_cpu = MAGIC_NUM;

	if (unlikely(virtual_cpu == MAGIC_NUM))
		virtual_cpu = dmi_name_in_vendors("QEMU")
				|| dmi_match(DMI_PRODUCT_NAME, "KVM Virtual Machine");

	return virtual_cpu;
}
EXPORT_SYMBOL(is_virtual);
