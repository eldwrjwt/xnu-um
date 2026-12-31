/*
 * Unit test for umtl_plan.c / umtl_json.c: parse a translator pipeline description (path in argv[1]) and print the
 * plan; then check the parser's refusals on crafted documents.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../umtl_plan.h"
#include "../umtl_json.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void dump(const struct uplan *p)
{
	printf("sets %u push %u bytes %u\n", p->nsets, p->npush, p->push_bytes);
	for (uint32_t i = 0; i < p->npush; i++)
		printf(" range stages 0x%x off %u size %u\n", p->push[i].stages, p->push[i].offset, p->push[i].size);
	for (uint32_t i = 0; i < p->nfields; i++)
		printf(" field kind %u pstage %u slot %u/%u off %u size %u\n", p->f[i].kind, p->f[i].push_stage,
		       p->f[i].slot_stage, p->f[i].slot_index, p->f[i].offset, p->f[i].size);
	for (uint32_t i = 0; i < p->nslots; i++)
		printf(" slot %u/%u write %u bounded %u win %u+%u align %u\n", p->slot[i].stage, p->slot[i].index,
		       p->slot[i].write, p->slot[i].bounded, p->slot[i].win_start, p->slot[i].win_len, p->slot[i].align);
	for (uint32_t i = 0; i < p->nbind; i++)
		printf(" bind %u buf %u rate %u stride %u\n", p->bind[i].binding, p->bind[i].buffer_index,
		       p->bind[i].input_rate, p->bind[i].stride);
	for (uint32_t i = 0; i < p->nattr; i++)
		printf(" attr loc %u bind %u fmt %u off %u\n", p->attr[i].location, p->attr[i].binding,
		       p->attr[i].format, p->attr[i].offset);
	printf(" topo %u ncolor %u", p->topology, p->ncolor);
	for (uint32_t i = 0; i < p->ncolor; i++) printf(" [fmt %u mask 0x%x]", p->color[i].format, p->color[i].write_mask);
	printf(" ndyn %u samples %u frag %d entry %s/%s\n", p->ndyn, p->samples, p->has_frag, p->entry[0], p->entry[1]);
}

static char *slurp(const char *path, long *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
	char *b = malloc((size_t)*n + 1);
	if (b && fread(b, 1, (size_t)*n, f) != (size_t)*n) { free(b); b = NULL; }
	fclose(f);
	if (b) b[*n] = 0;
	return b;
}

static int refuse(const char *doc)
{
	struct uplan p; char why[160] = "";
	int rc = uplan_parse(doc, (uint32_t)strlen(doc), &p, why, sizeof why);
	return rc == -45 && why[0];
}

/* 0.5: the translator's descriptions of two Apple kernels (metal2vulkan 01f1c20, --emit-meta; spirv path elided):
   MPSImage clear_histogram_buffer (one written buffer) and MPSCore copy_uint (a bounded argument buffer, a sampled
   and a written uint 2D texture, a sampler, TextureIntegerChannels) */
static const char k_clear[] =
	"{\"kind\":\"compute\",\"profile\":\"d37dd77e31847bd64cad5d21f3960ef3e7aadf796c1677b6f4b05006ac2ecb31\",\"stag"
	"es\":[{\"stage\":\"comp\",\"spirv\":\"out.spv\",\"entry_point\":\"main\",\"specialization\":{\"constants\":[{\"id\":0,\""
	"key\":{\"LocalSize\":\"X\"},\"size\":4,\"default\":1},{\"id\":1,\"key\":{\"LocalSize\":\"Y\"},\"size\":4,\"default\":1},{"
	"\"id\":2,\"key\":{\"LocalSize\":\"Z\"},\"size\":4,\"default\":1},{\"id\":3,\"key\":\"MultiRegion\",\"size\":4,\"default\":"
	"0},{\"id\":4,\"key\":\"DeepThreadgroup\",\"size\":4,\"default\":0},{\"id\":5,\"key\":{\"WorkgroupSize\":\"X\"},\"size\":"
	"4,\"default\":1},{\"id\":6,\"key\":{\"WorkgroupSize\":\"Y\"},\"size\":4,\"default\":1},{\"id\":7,\"key\":{\"WorkgroupSi"
	"ze\":\"Z\"},\"size\":4,\"default\":1}]},\"required_subgroup_size\":null,\"stage_flags\":0,\"reconvergence\":\"Guar"
	"anteed\",\"precision_notes\":[]}],\"layout\":{\"sets\":[{\"set\":0,\"bindings\":[],\"flags\":0}],\"push_constants\""
	":[{\"stages\":32,\"offset\":0,\"size\":72}]},\"interface\":{\"slots\":[[{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"in"
	"dex\":0},{\"Buffer\":{\"access\":{\"read\":false,\"write\":true},\"window\":\"Whole\",\"form\":\"Psb\",\"kind\":\"Buffer"
	"\"}}]],\"threadgroup\":[],\"push\":[{\"stage\":\"Kernel\",\"fields\":[{\"field\":\"DispatchRegion\",\"loc\":{\"Push\":{"
	"\"offset\":0}},\"size\":32},{\"field\":{\"SlotGuestBase\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0}},\"lo"
	"c\":{\"Push\":{\"offset\":32}},\"size\":8},{\"field\":{\"SlotBounds\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index"
	"\":0}},\"loc\":{\"Push\":{\"offset\":64}},\"size\":8}],\"push_range\":[0,72],\"argument_table_size\":0,\"tail_word"
	"\":null}],\"reaches_command_buffers\":false,\"command_writes\":{\"operations\":0,\"primitive_types\":0,\"kinds"
	"\":0},\"texture_writing_stages\":[],\"reads_unbound_resources\":false,\"writes_unbound_resources\":false,\"u"
	"nbound_storage_textures\":false,\"reaches_unbound_handles\":false,\"writes_memory\":true,\"numbered_sample"
	"rs\":[[\"Kernel\",[]]],\"stage_in\":[],\"handle_float_images\":false,\"handle_float_writes\":false,\"handle_im"
	"age_writes\":false},\"dependencies\":[{\"fact\":\"ThreadsPerThreadgroup\",\"mechanism\":\"Specialization\"},{\"f"
	"act\":\"LocalSizeLimits\",\"mechanism\":\"PlanTimeCheck\"},{\"fact\":\"DispatchGrid\",\"mechanism\":\"RegionSelect"
	"ed\"},{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"},{\"fact\":{\"DeviceAddresses\":{\"slot\":{\"stage\":\"K"
	"ernel\",\"class\":\"Buffer\",\"index\":0}}},\"mechanism\":\"PlanTimeCheck\"},{\"fact\":{\"AddressAlignment\":{\"slot"
	"\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0},\"align\":16}},\"mechanism\":\"PlanTimeCheck\"}],\"metal_in"
	"fo\":{\"max_total_threads_per_threadgroup\":1024,\"metal_max_total_threads_per_threadgroup\":1024,\"thread"
	"_execution_width\":32,\"static_threadgroup_memory_length\":0,\"support_indirect_command_buffers\":false},"
	"\"variant_bits\":0}";
static const char k_copy[] =
	"{\"kind\":\"compute\",\"profile\":\"d37dd77e31847bd64cad5d21f3960ef3e7aadf796c1677b6f4b05006ac2ecb31\",\"stag"
	"es\":[{\"stage\":\"comp\",\"spirv\":\"out.spv\",\"entry_point\":\"main\",\"specialization\":{\"constants\":[{\"id\":0,\""
	"key\":{\"LocalSize\":\"X\"},\"size\":4,\"default\":1},{\"id\":1,\"key\":{\"LocalSize\":\"Y\"},\"size\":4,\"default\":1},{"
	"\"id\":2,\"key\":{\"LocalSize\":\"Z\"},\"size\":4,\"default\":1},{\"id\":3,\"key\":\"MultiRegion\",\"size\":4,\"default\":"
	"0},{\"id\":4,\"key\":\"DeepThreadgroup\",\"size\":4,\"default\":0},{\"id\":5,\"key\":{\"WorkgroupSize\":\"X\"},\"size\":"
	"4,\"default\":1},{\"id\":6,\"key\":{\"WorkgroupSize\":\"Y\"},\"size\":4,\"default\":1},{\"id\":7,\"key\":{\"WorkgroupSi"
	"ze\":\"Z\"},\"size\":4,\"default\":1}]},\"required_subgroup_size\":null,\"stage_flags\":0,\"reconvergence\":\"Guar"
	"anteed\",\"precision_notes\":[\"DeviceDenormals\",\"DeviceSampling\"]}],\"layout\":{\"sets\":[{\"set\":0,\"binding"
	"s\":[],\"flags\":0},{\"set\":1,\"bindings\":[{\"binding\":0,\"ty\":2,\"count\":65536,\"stages\":2147483647,\"source\""
	":\"IdentityArray\",\"flags\":7,\"variables\":1},{\"binding\":1,\"ty\":3,\"count\":65536,\"stages\":2147483647,\"sou"
	"rce\":\"IdentityArray\",\"flags\":7,\"variables\":1},{\"binding\":2,\"ty\":0,\"count\":4000,\"stages\":2147483647,\""
	"source\":\"IdentityArray\",\"flags\":7,\"variables\":0},{\"binding\":3,\"ty\":0,\"count\":4000,\"stages\":214748364"
	"7,\"source\":\"IdentityArray\",\"flags\":7,\"variables\":0},{\"binding\":4,\"ty\":0,\"count\":4000,\"stages\":214748"
	"3647,\"source\":\"IdentityArray\",\"flags\":7,\"variables\":1},{\"binding\":5,\"ty\":4,\"count\":65536,\"stages\":21"
	"47483647,\"source\":\"IdentityArray\",\"flags\":7,\"variables\":0},{\"binding\":6,\"ty\":5,\"count\":65536,\"stages"
	"\":2147483647,\"source\":\"IdentityArray\",\"flags\":7,\"variables\":0}],\"flags\":2}],\"push_constants\":[{\"stag"
	"es\":32,\"offset\":0,\"size\":112}]},\"interface\":{\"slots\":[[{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0}"
	",{\"Buffer\":{\"access\":{\"read\":true,\"write\":false},\"window\":{\"Bounded\":{\"start\":0,\"len\":22}},\"form\":\"P"
	"sb\",\"kind\":\"Buffer\"}}],[{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\":0},{\"Texture\":{\"texture_type\":\"T"
	"ype2D\",\"sampled_type\":\"Uint\",\"depth_compare\":false,\"access\":{\"sample\":true,\"read\":false,\"write\":fals"
	"e},\"storage\":false,\"declared_format\":false,\"rows\":false}}],[{\"stage\":\"Kernel\",\"class\":\"Texture\",\"ind"
	"ex\":1},{\"Texture\":{\"texture_type\":\"Type2D\",\"sampled_type\":\"Uint\",\"depth_compare\":false,\"access\":{\"sa"
	"mple\":false,\"read\":false,\"write\":true},\"storage\":true,\"declared_format\":false,\"rows\":true}}],[{\"stag"
	"e\":\"Kernel\",\"class\":\"Sampler\",\"index\":0},{\"Sampler\":{\"compare\":false,\"coordinate_sensitive\":true}}]]"
	",\"threadgroup\":[],\"push\":[{\"stage\":\"Kernel\",\"fields\":[{\"field\":\"DispatchRegion\",\"loc\":{\"Push\":{\"offs"
	"et\":0}},\"size\":32},{\"field\":{\"SlotGuestBase\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0}},\"loc\":{\""
	"Push\":{\"offset\":32}},\"size\":8},{\"field\":{\"SlotGuestBase\":{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\""
	":0}},\"loc\":{\"Push\":{\"offset\":40}},\"size\":8},{\"field\":{\"SlotGuestBase\":{\"stage\":\"Kernel\",\"class\":\"Tex"
	"ture\",\"index\":1}},\"loc\":{\"Push\":{\"offset\":48}},\"size\":8},{\"field\":{\"SlotGuestBase\":{\"stage\":\"Kernel\""
	",\"class\":\"Sampler\",\"index\":0}},\"loc\":{\"Push\":{\"offset\":56}},\"size\":8},{\"field\":{\"TextureIntegerChann"
	"els\":{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\":1}},\"loc\":{\"Push\":{\"offset\":64}},\"size\":4},{\"field\""
	":\"ZeroAddress\",\"loc\":{\"Push\":{\"offset\":72}},\"size\":8},{\"field\":{\"SlotBounds\":{\"stage\":\"Kernel\",\"clas"
	"s\":\"Buffer\",\"index\":0}},\"loc\":{\"Push\":{\"offset\":104}},\"size\":8}],\"push_range\":[0,112],\"argument_tabl"
	"e_size\":0,\"tail_word\":null}],\"reaches_command_buffers\":false,\"command_writes\":{\"operations\":0,\"primi"
	"tive_types\":0,\"kinds\":0},\"texture_writing_stages\":[\"Kernel\"],\"reads_unbound_resources\":false,\"writes"
	"_unbound_resources\":false,\"unbound_storage_textures\":false,\"reaches_unbound_handles\":false,\"writes_m"
	"emory\":true,\"numbered_samplers\":[[\"Kernel\",[\"Write\"]]],\"stage_in\":[],\"handle_float_images\":false,\"ha"
	"ndle_float_writes\":false,\"handle_image_writes\":false},\"dependencies\":[{\"fact\":\"ThreadsPerThreadgroup"
	"\",\"mechanism\":\"Specialization\"},{\"fact\":\"LocalSizeLimits\",\"mechanism\":\"PlanTimeCheck\"},{\"fact\":\"Disp"
	"atchGrid\",\"mechanism\":\"RegionSelected\"},{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"},{\"fact\":{\"D"
	"eviceAddresses\":{\"slot\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0}}},\"mechanism\":\"PlanTimeCheck\"}"
	",{\"fact\":{\"AddressAlignment\":{\"slot\":{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0},\"align\":8}},\"mech"
	"anism\":\"PlanTimeCheck\"}],\"metal_info\":{\"max_total_threads_per_threadgroup\":1024,\"metal_max_total_thr"
	"eads_per_threadgroup\":1024,\"thread_execution_width\":32,\"static_threadgroup_memory_length\":0,\"support"
	"_indirect_command_buffers\":false},\"variant_bits\":0}";

/* doc with the first occurrence of from replaced by to: must be refused (a NULL to: must still parse) */
static int edit_refused(const char *doc, const char *from, const char *to, int want_refused)
{
	const char *at = strstr(doc, from);
	if (!at) {
		fprintf(stderr, "edit: %s not found\n", from);
		return 0;
	}
	size_t n = strlen(doc) - strlen(from) + strlen(to) + 1;
	char *m = malloc(n);
	if (!m)
		return 0;
	snprintf(m, n, "%.*s%s%s", (int)(at - doc), doc, to, at + strlen(from));
	struct uplan p; char why[160] = "";
	int rc = uplan_parse(m, (uint32_t)strlen(m), &p, why, sizeof why);
	free(m);
	if (want_refused && rc == 0)
		fprintf(stderr, "edit %s -> %s accepted\n", from, to);
	if (!want_refused && rc)
		fprintf(stderr, "edit %s -> %s refused: %s\n", from, to, why);
	return want_refused ? rc == -45 && why[0] : rc == 0;
}

static void test_compute(void)
{
	struct uplan p; char why[160] = "";
	CHECK(uplan_parse(k_clear, (uint32_t)strlen(k_clear), &p, why, sizeof why) == 0);
	CHECK(p.compute && !strcmp(p.entry[2], "main") && p.nspec == 8 && p.max_threads == 1024 && p.exec_width == 32 &&
	      !p.static_tg_mem && p.writes_memory && !p.local_multiple && !p.bindless && p.npush == 1 &&
	      p.push[0].stages == 0x20 && p.push_bytes == 72 && p.nslots == 1 && p.slot[0].stage == UP_STAGE_KERNEL &&
	      p.slot[0].write && !p.slot[0].bounded && p.slot[0].align == 16 && p.nfields == 3);
	CHECK(p.f[0].kind == UPF_DISPATCH_REGION && p.f[0].offset == 0 && p.f[0].size == 32 && p.f[0].push_stage == 2 &&
	      p.f[1].kind == UPF_SLOT_BASE && p.f[1].offset == 32 && p.f[1].slot_stage == 2 &&
	      p.f[2].kind == UPF_SLOT_BOUNDS && p.f[2].offset == 64);
	unsigned keys = 0;
	for (uint32_t i = 0; i < p.nspec; i++)
		keys |= 1u << p.spec[i].key;
	CHECK(keys == ((1u << UPS_NKEYS) - 1) - (1u << UPS_FLAT));   /* every key but FlatLocalSize */
	CHECK(p.spec[3].id == 3 && p.spec[3].key == UPS_MULTI_REGION && p.spec[5].key == UPS_WG_X);
	CHECK(uplan_parse(k_copy, (uint32_t)strlen(k_copy), &p, why, sizeof why) == 0);
	CHECK(p.compute && p.bindless && p.nres == 3 && p.nslots == 1 && p.slot[0].bounded && p.slot[0].win_len == 22 &&
	      p.push_bytes == 112);
	int sampled = 0, written = 0, smp = 0, intch = 0, ids = 0;
	for (uint32_t i = 0; i < p.nres; i++) {
		sampled += !p.res[i].sampler && p.res[i].index == 0 && p.res[i].read && !p.res[i].write && p.res[i].integer;
		written += !p.res[i].sampler && p.res[i].index == 1 && !p.res[i].read && p.res[i].write && p.res[i].storage;
		smp += p.res[i].sampler && p.res[i].stage == 2;
	}
	for (uint32_t i = 0; i < p.nfields; i++) {
		intch += p.f[i].kind == UPF_TEX_INTCH && p.f[i].slot_index == 1 && p.f[i].offset == 64 && p.f[i].size == 4;
		ids += p.f[i].kind == UPF_TEX_ID || p.f[i].kind == UPF_SMP_ID;
	}
	CHECK(sampled == 1 && written == 1 && smp == 1 && intch == 1 && ids == 3);
	/* refusals */
	CHECK(edit_refused(k_clear, "\"kind\":\"compute\"", "\"kind\":\"tile\"", 1));
	CHECK(edit_refused(k_clear, "\"stage\":\"comp\"", "\"stage\":\"vert\"", 1));
	CHECK(edit_refused(k_clear, "\"MultiRegion\"", "\"SubgroupSize\"", 1));                  /* unknown key */
	CHECK(edit_refused(k_clear, "\"MultiRegion\",\"size\":4", "\"MultiRegion\",\"size\":8", 1));
	CHECK(edit_refused(k_clear, "{\"id\":1,", "{\"id\":0,", 1));                              /* duplicate id */
	CHECK(edit_refused(k_clear, "{\"LocalSize\":\"Z\"}", "{\"WorkgroupSize\":\"Z\"}", 1)); /* no LocalSize Z */
	CHECK(edit_refused(k_clear, "\"stages\":32", "\"stages\":1", 1));                         /* vertex range */
	CHECK(edit_refused(k_clear, "{\"stage\":\"Kernel\",\"class\":\"Buffer\",\"index\":0},{\"Buffer\"",
	                   "{\"stage\":\"Vertex\",\"class\":\"Buffer\",\"index\":0},{\"Buffer\"", 1));
	CHECK(edit_refused(k_clear, "\"loc\":{\"Push\":{\"offset\":0}},\"size\":32",
	                   "\"loc\":{\"Push\":{\"offset\":8}},\"size\":32", 1));             /* region misaligned */
	CHECK(edit_refused(k_clear, "\"loc\":{\"Push\":{\"offset\":0}},\"size\":32",
	                   "\"loc\":{\"Push\":{\"offset\":0}},\"size\":16", 1));
	CHECK(edit_refused(k_clear, "\"reads_unbound_resources\":false", "\"reads_unbound_resources\":true", 1));
	CHECK(edit_refused(k_clear, "\"writes_unbound_resources\":false", "\"writes_unbound_resources\":true", 1));
	CHECK(edit_refused(k_clear, "\"reaches_unbound_handles\":false", "\"reaches_unbound_handles\":true", 1));
	CHECK(edit_refused(k_clear, "\"reaches_command_buffers\":false", "\"reaches_command_buffers\":true", 1));
	CHECK(edit_refused(k_clear, "\"threadgroup\":[]", "\"threadgroup\":[{\"index\":0}]", 1));
	CHECK(edit_refused(k_clear, "{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"}",
	                   "{\"fact\":\"SampleCount\",\"mechanism\":\"None\"}", 1));
	CHECK(edit_refused(k_clear, "{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"}",
	                   "{\"fact\":{\"ThreadgroupMemoryLength\":{\"index\":0}},\"mechanism\":\"Specialization\"}", 1));
	CHECK(edit_refused(k_clear, "{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"}",
	                   "{\"fact\":{\"LocalSizeConstraint\":{\"multiple\":32}},\"mechanism\":\"PlanTimeCheck\"}", 0));
	CHECK(edit_refused(k_clear, "{\"fact\":\"IndirectGroupCount\",\"mechanism\":\"None\"}",
	                   "{\"fact\":{\"LocalSizeConstraint\":{\"multiple\":0}},\"mechanism\":\"PlanTimeCheck\"}", 1));
	CHECK(edit_refused(k_clear, "\"max_total_threads_per_threadgroup\":1024", "\"max_total_threads_per_threadgroup\":2048", 1));
	CHECK(edit_refused(k_clear, "\"static_threadgroup_memory_length\":0", "\"static_threadgroup_memory_length\":40000", 1));
	CHECK(edit_refused(k_clear, "\"support_indirect_command_buffers\":false", "\"support_indirect_command_buffers\":true", 1));
	CHECK(edit_refused(k_clear, "\"variant_bits\":0", "\"variant_bits\":1", 1));
	CHECK(edit_refused(k_clear, "\"metal_info\"", "\"metal_nfo\"", 1));
	CHECK(edit_refused(k_clear, "\"dependencies\"", "\"graphics\":{},\"dependencies\"", 1));
	CHECK(edit_refused(k_copy, "\"write\":true},\"storage\":true", "\"write\":true},\"storage\":false", 1));
	CHECK(edit_refused(k_copy, "{\"TextureIntegerChannels\":{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\":1}}",
	                   "{\"TextureIntegerChannels\":{\"stage\":\"Kernel\",\"class\":\"Texture\",\"index\":5}}", 1));
	CHECK(edit_refused(k_copy, "\"size\":4},{\"field\":\"ZeroAddress\"", "\"size\":8},{\"field\":\"ZeroAddress\"", 1));
	CHECK(edit_refused(k_copy, "\"unbound_storage_textures\":false", "\"unbound_storage_textures\":true", 1));
	/* a render description keeps refusing a written texture */
	/* truncations and mutations of both: clean refusals (ASan/UBSan) */
	const char *docs[2] = { k_clear, k_copy };
	uint64_t r = 0x9e3779b97f4a7c15ull;
	int accepted = 0;
	for (int dI = 0; dI < 2; dI++) {
		size_t n = strlen(docs[dI]);
		char *m = malloc(n + 1);
		for (size_t k = 0; k < n; k += 5) {
			struct uplan q; char w[160];
			(void)uplan_parse(docs[dI], (uint32_t)k, &q, w, sizeof w);
		}
		static const char tok[] = "{}[]:,\"0123456789-eE.tfn\\ ";
		for (int it = 0; m && it < 20000; it++) {
			memcpy(m, docs[dI], n + 1);
			int k = 1 + (int)(r % 4);
			for (int q = 0; q < k; q++) {
				r ^= r << 13; r ^= r >> 7; r ^= r << 17;
				m[r % (uint64_t)n] = (r >> 32) % 3 ? tok[(r >> 40) % (sizeof(tok) - 1)] : (char)(r >> 48);
			}
			struct uplan q; char w[160];
			accepted += uplan_parse(m, (uint32_t)n, &q, w, sizeof w) == 0;
		}
		free(m);
	}
	printf("compute mutations: 40000 parsed, %d still accepted\n", accepted);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int a = 1; a < argc; a++) {
		long n = 0; char *j = slurp(argv[a], &n);
		CHECK(j != NULL);
		if (j) {
			struct uplan p; char why[160] = "";
			int rc = uplan_parse(j, (uint32_t)n, &p, why, sizeof why);
			printf("rc %d %s\n", rc, why);
			CHECK(rc == 0);
			if (!rc && p.compute) {
				dump(&p);
				CHECK(p.entry[2][0] && p.nspec >= 3 && p.push[0].stages == 0x20);
			} else if (!rc && p.bindless && (p.atab[0] || p.atab[1])) {
				/* QuartzCore fixed_vert_lpf_gen + fixed_frag_lpf_cpf (fc_generic): a fragment parameter block
				   with 13 textures, 2 sampler slots and 2 constexpr samplers in it (27 fields) */
				dump(&p);
				CHECK(p.nsets == 2 && p.nres == 15 && !p.atab[0] && p.atab[1] == 208 && p.atab[1] % 16 == 0);
				int ta = 0, cs = 0, in_tab = 0;
				for (uint32_t i = 0; i < p.nfields; i++) {
					ta += p.f[i].kind == UPF_ATAB_ADDR && !p.f[i].in_table && p.f[i].push_stage == 1;
					cs += p.f[i].kind == UPF_CSAMPLER && p.f[i].size == 4 && p.f[i].in_table;
					in_tab += p.f[i].in_table;
				}
				CHECK(ta == 1 && cs == 2 && in_tab == 27);
			} else if (!rc && p.bindless) {
				/* SkyLight SimpleVertex + SimpleTextureFragment: one sampled 2D texture and one sampler */
				dump(&p);
				CHECK(p.nsets == 2 && p.nres == 2);
				int tex = 0, smp = 0;
				for (uint32_t i = 0; i < p.nres; i++) {
					tex += !p.res[i].sampler && p.res[i].tex_type == 2 && p.res[i].stage == 1;
					smp += p.res[i].sampler && p.res[i].stage == 1;
				}
				CHECK(tex == 1 && smp == 1);
				int ft = 0, fs = 0;
				for (uint32_t i = 0; i < p.nfields; i++) {
					ft += p.f[i].kind == UPF_TEX_ID && p.f[i].size == 8;
					fs += p.f[i].kind == UPF_SMP_ID && p.f[i].size == 8;
				}
				CHECK(ft == 1 && fs == 1);
			} else if (!rc) {
				dump(&p);
				CHECK(p.nbind == 1 && p.bind[0].stride == 32);
				CHECK(p.nattr == 2);
				CHECK(p.ncolor == 1 && p.color[0].format == 44);
				CHECK(p.has_frag);
				int base = 0;
				for (uint32_t i = 0; i < p.nfields; i++)
					if (p.f[i].kind == UPF_SLOT_BASE && p.f[i].slot_index == 1) base = 1;
				CHECK(base);
			}
			/* every truncation must parse-fail or refuse cleanly, never crash */
			for (long k = 0; k < n; k += 7) {
				struct uplan q; char w[160];
				(void)uplan_parse(j, (uint32_t)k, &q, w, sizeof w);
			}
			/* mutations (the description is translator output a guest library can steer): ASan/UBSan clean */
			char *m = malloc((size_t)n + 1);
			uint64_t r = 0x2545f4914f6cdd1dull;
			int accepted = 0;
			static const char tok[] = "{}[]:,\"0123456789-eE.tfn\\ ";
			for (int it = 0; m && it < 40000; it++) {
				memcpy(m, j, (size_t)n + 1);
				int k = 1 + (int)(r % 4);
				for (int q = 0; q < k; q++) {
					r ^= r << 13; r ^= r >> 7; r ^= r << 17;
					m[r % (uint64_t)n] = (r >> 32) % 3 ? tok[(r >> 40) % (sizeof(tok) - 1)] : (char)(r >> 48);
				}
				struct uplan q; char w[160];
				accepted += uplan_parse(m, (uint32_t)n, &q, w, sizeof w) == 0;
			}
			free(m);
			printf("mutations: 40000 parsed, %d still accepted\n", accepted);
			free(j);
		}
	}
	CHECK(refuse(""));
	CHECK(refuse("{"));
	CHECK(refuse("[1,2]"));
	CHECK(refuse("{\"kind\":\"Compute\"}"));
	test_compute();
	char deep[400]; memset(deep, '[', 200); deep[200] = 0;
	CHECK(refuse(deep));
	CHECK(refuse("{\"kind\":\"Render\",\"stages\":\"x\"}"));
	struct ujs_doc d; const char *err = NULL;
	const char *good = "{\"a\":[1,2.5,\"x\\n\",true,null],\"b\":{\"c\":4294967295}}";
	CHECK(ujs_parse(good, strlen(good), &d, &err) == 0);
	if (d.root) {
		uint32_t u = 0;
		CHECK(ujs_u32(ujs_get(ujs_get(d.root, "b"), "c"), &u) == 0 && u == 4294967295u);
		CHECK(ujs_at(ujs_get(d.root, "a"), 1)->is_int == 0);
		CHECK(ujs_is(ujs_at(ujs_get(d.root, "a"), 2), "x\n"));
		CHECK(ujs_at(ujs_get(d.root, "a"), 5) == NULL);
		ujs_free(&d);
	}
	CHECK(ujs_parse("{\"a\":1,}", 8, &d, &err) != 0);
	CHECK(ujs_parse("{\"a\":01}", 8, &d, &err) != 0);
	CHECK(ujs_parse("[1.]", 4, &d, &err) != 0);
	CHECK(ujs_parse("[1e]", 4, &d, &err) != 0);
	CHECK(ujs_parse("\"\\ud800\"", 8, &d, &err) == 0 && ujs_is(d.root, "?"));
	ujs_free(&d);
	printf("test_umtl_plan: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
