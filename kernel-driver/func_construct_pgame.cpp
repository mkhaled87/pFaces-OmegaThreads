/*
 * func_construct_pgame.cpp
 *
 *  Created on: 10.09.2020
 *      Author: M. Khaled
 *  Refactored: Pure pFaces VM data-parallel OpenCL parity game constructor
 *              (BFS frontier expansion, 3-level Blelloch prefix-sum, 1-pass CSR).
 */

#include "omega.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace pFacesOmegaKernels {

	/* Kernel function names & argument lists (must match omega.mem & omega_pgame_construct.cl) */
	static const std::string fn_pg_init_maps     = "pgame_init_maps";
	static const std::string fn_pg_init_root     = "pgame_init_root";
	static const std::string fn_pg_bfs_sys       = "pgame_bfs_expand_sys";
	static const std::string fn_pg_bfs_env       = "pgame_bfs_expand_env";
	static const std::string fn_pg_count_sys_deg = "pgame_count_sys_deg";
	static const std::string fn_pg_scan_l0       = "pgame_scan_l0";
	static const std::string fn_pg_scan_l1       = "pgame_scan_l1";
	static const std::string fn_pg_scan_l2       = "pgame_scan_l2";
	static const std::string fn_pg_scan_add      = "pgame_scan_add";
	static const std::string fn_pg_fill_sys_csr  = "pgame_fill_sys_csr";
	static const std::string fn_pg_fill_env_csr  = "pgame_fill_env_csr";

	namespace {
		inline uint32_t ceilDivU32(uint32_t a, uint32_t b) {
			return (a == 0u) ? 1u : ((a + b - 1u) / b);
		}

		inline void addWriteBuf(
			std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
			const cl::Device& dev,
			const pFacesOmega& k,
			const std::string& fn,
			const std::string& argName
		) {
			const size_t fIdx = k.getKernelFunctionIndex(fn);
			const auto& kf = k.getKernelFunction(fIdx);
			const size_t aIdx = kf.getArgIndex(argName);
			auto instr = std::make_shared<pfacesInstruction>();
			instr->setAsWriteDeviceBuffer(
				std::make_shared<pfacesDeviceWriteJob>(dev, fIdx, kf.countArguments(), aIdx));
			instrList.push_back(instr);
		}

		inline void addReadBuf(
			std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
			const cl::Device& dev,
			const pFacesOmega& k,
			const std::string& fn,
			const std::string& argName
		) {
			const size_t fIdx = k.getKernelFunctionIndex(fn);
			const auto& kf = k.getKernelFunction(fIdx);
			const size_t aIdx = kf.getArgIndex(argName);
			auto instr = std::make_shared<pfacesInstruction>();
			instr->setAsReadDeviceBuffer(
				std::make_shared<pfacesDeviceReadJob>(dev, fIdx, kf.countArguments(), aIdx));
			instrList.push_back(instr);
		}

		inline void addUpdateArg(
			std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
			const pFacesOmega& k,
			const std::string& fn,
			const std::string& argName
		) {
			const size_t fIdx = k.getKernelFunctionIndex(fn);
			const size_t aIdx = k.getKernelFunction(fIdx).getArgIndex(argName);
			auto instr = std::make_shared<pfacesInstruction>();
			instr->setAsUpdateKernelFunctionArgument(fIdx, aIdx);
			instrList.push_back(instr);
		}

		inline void addExecTask(
			std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
			const cl::Device& dev,
			const pFacesOmega& k,
			const std::string& fn,
			std::shared_ptr<pfacesDeviceExecuteTask>& taskHandle,
			const cl::NDRange& initLocal = cl::NullRange
		) {
			const size_t fIdx = k.getKernelFunctionIndex(fn);
			const size_t nArgs = k.getKernelFunction(fIdx).countArguments();
			taskHandle = std::make_shared<pfacesDeviceExecuteTask>(
				cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), initLocal);
			auto job = std::make_shared<pfacesDeviceExecuteJob>(dev);
			job->setKernelFunctionIdx(static_cast<int>(fIdx), nArgs);
			job->addTask(taskHandle);
			auto instr = std::make_shared<pfacesInstruction>();
			instr->setAsDeviceExecute(job);
			instrList.push_back(instr);
		}
	}

	/* =====================================================================
	 * CPU Reference Oracle helpers (enabled via OMEGA_USE_CPU_REFERENCE=1)
	 * ===================================================================== */
	std::vector<symbolic_t> get_sym_posts(symbolic_t x_flat, symbolic_t u_flat) {
		static size_t buff0Idx = pKernel->getBufferIndex(construct_symmodel_func_name, construct_symmodel_arg_names[0], pKernel->memReport);
		static concrete_t* pData = (concrete_t*)pKernel->dataPool[buff0Idx].first;
		static const std::vector<concrete_t>& ssLb = pKernel->x_lb;
		static const std::vector<concrete_t>& ssUb = pKernel->x_ub;
		static const std::vector<concrete_t>& ssEta = pKernel->x_qs;
		static const std::vector<symbolic_t>& ssWidths = pKernel->x_widths;
		static size_t ssDim = pKernel->x_dim;
		static size_t num_cons_in_xu_struct = pKernel->size_struct_xu_posts / sizeof(concrete_t);

		static bool calledBefore = false;
		static std::vector<symbolic_t> first_cell_in_dim;
		static std::vector<symbolic_t> dim_posts_count;
		static std::vector<symbolic_t> postcell;
		static std::vector<concrete_t> rectLb;
		static std::vector<concrete_t> rectUb;

		if (!calledBefore) {
			first_cell_in_dim.resize(ssDim);
			dim_posts_count.resize(ssDim);
			postcell.resize(ssDim);
			rectLb.resize(ssDim);
			rectUb.resize(ssDim);

			for (size_t i = 0; i < ssDim; i++) {
				if (i == 0)
					first_cell_in_dim[i] = 1;
				else
					first_cell_in_dim[i] = first_cell_in_dim[i - 1] * ssWidths[i - 1];
			}
			calledBefore = true;
		}

		bool out_of_domain = false;
		size_t xu_flat = x_flat * pKernel->u_symbols + u_flat;
		for (size_t i = 0; i < ssDim; i++) {
			rectLb[i] = pData[xu_flat * num_cons_in_xu_struct + i];
			rectUb[i] = pData[xu_flat * num_cons_in_xu_struct + ssDim + i];

			if (rectLb[i] < ssLb[i] || rectUb[i] > ssUb[i]) {
				out_of_domain = true;
				break;
			}
		}
		if (out_of_domain) {
			return {std::numeric_limits<symbolic_t>::max()};
		}

		std::vector<symbolic_t> sym_lb = OmegaUtils::Conc2Symbolic(rectLb, ssEta, ssLb);
		std::vector<symbolic_t> sym_ub = OmegaUtils::Conc2Symbolic(rectUb, ssEta, ssLb);
		symbolic_t n_rect_symbols = 1;
		for (unsigned int j = 0; j < ssDim; j++) {
			dim_posts_count[j] = sym_ub[j] - sym_lb[j] + 1;
			n_rect_symbols *= dim_posts_count[j];
			postcell[j] = 0;
		}

		std::vector<symbolic_t> ret(n_rect_symbols);
		for (size_t p = 0; p < n_rect_symbols; p++) {
			size_t post_x_flat = 0;
			for (size_t i = 0; i < ssDim; i++)
				post_x_flat += (sym_lb[i] + postcell[i]) * first_cell_in_dim[i];

			ret[p] = post_x_flat;

			postcell[0]++;
			for (size_t i = 0; i < ssDim - 1; i++) {
				if (postcell[i] == dim_posts_count[i]) {
					postcell[i] = 0;
					postcell[i + 1]++;
				}
			}
		}
		return ret;
	}

	symbolic_t L_x(symbolic_t x) {
		static size_t buff0Idx = pKernel->getBufferIndex(discover_x_aps_func_name, discover_x_aps_arg_names[0], pKernel->memReport);
		static cl_uint* pMasks = (cl_uint*)pKernel->dataPool[buff0Idx].first;
		if (x >= pKernel->x_symbols)
			throw std::runtime_error(
				std::string("pFacesOmega::L_x: invalid symbolic state x=") + std::to_string(x));
		return (symbolic_t)pMasks[x];
	}

	symbolic_t L_u(symbolic_t u) {
		static size_t buff0Idx = pKernel->getBufferIndex(discover_u_aps_func_name, discover_u_aps_arg_names[0], pKernel->memReport);
		static cl_uint* pMasks = (cl_uint*)pKernel->dataPool[buff0Idx].first;
		if (u >= pKernel->u_symbols)
			throw std::runtime_error(
				std::string("pFacesOmega::L_u: invalid symbolic state u=") + std::to_string(u));
		return (symbolic_t)pMasks[u];
	}

	size_t construct_pgame_cpu(void* pPackedKernel, void* pPackedParallelProgram) {
		(void)pPackedParallelProgram;
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		k->pParityGame->constructArena();

		pfacesTerminal::showInfoMessage(
			std::string("construct_pgame: The PGame has ") +
			std::to_string(k->pParityGame->get_n_env_nodes()) + std::string(" model nodes, ") +
			std::to_string(k->pParityGame->get_n_env_edges()) + std::string(" model edges, ") +
			std::to_string(k->pParityGame->get_n_sys_nodes()) + std::string(" controller nodes, and ") +
			std::to_string(k->pParityGame->get_n_sys_edges()) + std::string(" controller edges."));
		return 0;
	}

	/* =====================================================================
	 * Pure pFaces VM Host Coordination Callbacks (ZERO direct OpenCL calls!)
	 * ===================================================================== */
	size_t pgame_host_prepare_init(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		if (k->pgame_trivial_top || k->pgame_trivial_bottom) {
			k->pgame_n_env_nodes = 1;
			k->pgame_n_env_edges = 0;
			k->pgame_n_sys_nodes = 0;
			k->pgame_n_sys_edges = 0;
			k->pgame_bfs_levels = 0;
			pfacesTerminal::showInfoMessage(
				"construct_pgame: Trivial DPA initial state detected (0 BFS levels).");
			return 1; // skip GPU construction
		}

		const uint64_t n_x_ext = static_cast<uint64_t>(k->x_symbols) + 1ULL;
		const uint64_t N_QX  = static_cast<uint64_t>(k->pgame_n_q) * n_x_ext;
		const uint64_t N_QXU = N_QX * static_cast<uint64_t>(k->u_symbols);

		// Validate allocation fits device memory limits via pFaces machine identifier
		const size_t primaryDevIdx = prog->getTargetDevicesIndicies()[0];
		const size_t maxAlloc = prog->getMachine().getMaxMemoryAlloc({primaryDevIdx})[0];
		if ((N_QXU + 1ULL) * sizeof(uint64_t) > maxAlloc) {
			throw std::runtime_error(
				"construct_pgame: dense env_node_qxu table (" +
				std::to_string(((N_QXU + 1ULL) * sizeof(uint64_t)) >> 20) +
				" MiB) exceeds pFaces max device memory allocation (" +
				std::to_string(maxAlloc >> 20) + " MiB).");
		}

		// Size dynamic BFS buffers in pFaces dataPool (bound by following UPDATE_KERNEL_FUNC_ARG instructions)
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_maps, "sys_id_map",   k->memReport), N_QX * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_maps, "env_id_map",   k->memReport), N_QXU * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root, "sys_node_qx",  k->memReport), N_QX * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root, "sys_front_a",  k->memReport), N_QX * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root, "env_deg",      k->memReport), (N_QXU + 1ULL) * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "sys_front_b",  k->memReport), N_QX * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "env_node_qxu", k->memReport), (N_QXU + 1ULL) * sizeof(uint64_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "env_front",    k->memReport), (N_QXU + 1ULL) * sizeof(uint32_t));

		// Populate pg_cfg and pg_counts
		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_maps, "pg_cfg", k->memReport)].first);
		std::fill_n(cfg, static_cast<size_t>(PG_CFG_LEN), 0u);
		cfg[PG_CFG_N_X]         = static_cast<uint32_t>(k->x_symbols);
		cfg[PG_CFG_N_X_EXT]     = static_cast<uint32_t>(n_x_ext);
		cfg[PG_CFG_N_U]         = static_cast<uint32_t>(k->u_symbols);
		cfg[PG_CFG_N_INIT]      = static_cast<uint32_t>(k->pgame_unique_init.size());
		cfg[PG_CFG_Q0]          = 0u;
		cfg[PG_CFG_HAS_X_APS]   = k->dont_discover_x_aps ? 0u : 1u;
		cfg[PG_CFG_HAS_U_APS]   = k->dont_discover_u_aps ? 0u : 1u;
		cfg[PG_CFG_N_STATE_APS] = static_cast<uint32_t>(k->pSymSpec->count_state_APs());
		cfg[PG_CFG_N_LETTERS]   = k->pgame_n_letters;
		cfg[PG_CFG_N_QX_LO]     = static_cast<uint32_t>(N_QX & 0xFFFFFFFFULL);
		cfg[PG_CFG_N_QX_HI]     = static_cast<uint32_t>(N_QX >> 32);
		cfg[PG_CFG_N_QXU_LO]    = static_cast<uint32_t>(N_QXU & 0xFFFFFFFFULL);
		cfg[PG_CFG_N_QXU_HI]    = static_cast<uint32_t>(N_QXU >> 32);
		cfg[PG_CFG_FRONT_SZ]    = 0u;
		cfg[PG_CFG_FRONT_TOGGLE]= 0u;

		uint32_t* counts = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_root, "pg_counts", k->memReport)].first);
		counts[0] = 0u; // n_sys
		counts[1] = 1u; // n_env (reserve env_id = 0 for initial dummy env node)
		counts[2] = 0u; // sys_front_sz
		counts[3] = 0u; // env_front_sz

		k->pgame_bfs_levels = 0;
		k->pgame_front_toggle = 0;

		const size_t initMapsRange = static_cast<size_t>(std::max<uint64_t>(1ULL, std::max(N_QX, N_QXU)));
		const size_t initRootRange = std::max<size_t>(1, k->pgame_unique_init.size());
		k->spTaskPgInitMaps->setNdRangeGlobal(cl::NDRange(initMapsRange, 1, 1));
		k->spTaskPgInitRoot->setNdRangeGlobal(cl::NDRange(initRootRange, 1, 1));
		return 0;
	}

	size_t pgame_host_bfs_prepare_sys(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		uint32_t* counts = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_root, "pg_counts", k->memReport)].first);
		const uint32_t cur_sys_front_sz = counts[2];
		if (cur_sys_front_sz == 0u) {
			k->pgame_n_sys_nodes = counts[0];
			k->pgame_n_env_nodes = counts[1];
			return 1; // exit BFS loop
		}

		k->pgame_bfs_levels++;
		counts[2] = 0u; // reset next_sys_front_sz
		counts[3] = 0u; // reset next_env_front_sz

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_maps, "pg_cfg", k->memReport)].first);
		cfg[PG_CFG_FRONT_SZ]     = cur_sys_front_sz;
		cfg[PG_CFG_FRONT_TOGGLE] = k->pgame_front_toggle;

		const size_t work = static_cast<size_t>(cur_sys_front_sz) * k->u_symbols;
		k->spTaskPgBfsSys->setNdRangeGlobal(cl::NDRange(std::max<size_t>(1, work), 1, 1));
		return 0;
	}

	size_t pgame_host_bfs_prepare_env(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		uint32_t* counts = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_root, "pg_counts", k->memReport)].first);
		const uint32_t env_front_sz = counts[3];
		if (env_front_sz == 0u) {
			k->pgame_n_sys_nodes = counts[0];
			k->pgame_n_env_nodes = counts[1];
			return 1; // exit BFS loop
		}

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_maps, "pg_cfg", k->memReport)].first);
		cfg[PG_CFG_FRONT_SZ] = env_front_sz;
		// Note: cfg[PG_CFG_FRONT_TOGGLE] stays at current level's toggle for pgame_bfs_expand_env;
		// flip host toggle for the next BFS level.
		k->pgame_front_toggle ^= 1u;

		k->spTaskPgBfsEnv->setNdRangeGlobal(cl::NDRange(static_cast<size_t>(env_front_sz), 1, 1));
		return 0;
	}

	size_t pgame_host_prepare_scan(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t wg = static_cast<uint32_t>(k->pgame_scan_wg);
		const uint32_t sys_nb1 = ceilDivU32(k->pgame_n_sys_nodes, wg);
		const uint32_t sys_nb2 = ceilDivU32(sys_nb1, wg);
		const uint32_t env_nb1 = ceilDivU32(k->pgame_n_env_nodes, wg);
		const uint32_t env_nb2 = ceilDivU32(env_nb1, wg);

		if (sys_nb2 > wg || env_nb2 > wg) {
			throw std::runtime_error(
				"construct_pgame: reachable game nodes exceed 3-level Blelloch scan capacity (" +
				std::to_string(static_cast<uint64_t>(wg) * wg * wg) + ").");
		}

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_init_maps, "pg_cfg", k->memReport)].first);
		cfg[PG_CFG_N_SYS]   = k->pgame_n_sys_nodes;
		cfg[PG_CFG_N_ENV]   = k->pgame_n_env_nodes;
		cfg[PG_CFG_SYS_NB1] = sys_nb1;
		cfg[PG_CFG_SYS_NB2] = sys_nb2;
		cfg[PG_CFG_ENV_NB1] = env_nb1;
		cfg[PG_CFG_ENV_NB2] = env_nb2;

		// Shrink BFS frontier buffers no longer needed
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root, "sys_front_a", k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "sys_front_b", k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "env_front",   k->memReport), 4);

		// Allocate exact-sized degree, CSR offset, and Level-1 scan buffers
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_count_sys_deg, "sys_deg",         k->memReport), std::max<size_t>(1, k->pgame_n_sys_nodes) * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_scan_l0,       "sys_succs_begin", k->memReport), (static_cast<size_t>(k->pgame_n_sys_nodes) + 1) * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_scan_l0,       "env_succs_begin", k->memReport), (static_cast<size_t>(k->pgame_n_env_nodes) + 1) * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_scan_l0,       "scan_l1_buf",     k->memReport), 2 * static_cast<size_t>(sys_nb1 + env_nb1) * sizeof(uint32_t));

		k->spTaskPgCountSysDeg->setNdRangeGlobal(cl::NDRange(std::max<size_t>(1, k->pgame_n_sys_nodes), 1, 1));
		k->spTaskPgScanL0->setNdRangeGlobal(cl::NDRange(static_cast<size_t>(sys_nb1 + env_nb1) * wg, 1, 1));
		k->spTaskPgScanL0->setNdRangeLocal(cl::NDRange(wg, 1, 1));
		k->spTaskPgScanL1->setNdRangeGlobal(cl::NDRange(static_cast<size_t>(sys_nb2 + env_nb2) * wg, 1, 1));
		k->spTaskPgScanL1->setNdRangeLocal(cl::NDRange(wg, 1, 1));
		k->spTaskPgScanL2->setNdRangeGlobal(cl::NDRange(2 * static_cast<size_t>(wg), 1, 1));
		k->spTaskPgScanL2->setNdRangeLocal(cl::NDRange(wg, 1, 1));
		k->spTaskPgScanAdd->setNdRangeGlobal(cl::NDRange(static_cast<size_t>(sys_nb1 + env_nb1) * wg, 1, 1));
		k->spTaskPgScanAdd->setNdRangeLocal(cl::NDRange(wg, 1, 1));
		return 0;
	}

	size_t pgame_host_prepare_csr_fill(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* scan_l2 = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_pg_scan_l1, "scan_l2_buf", k->memReport)].first);
		k->pgame_n_sys_edges = scan_l2[4 * k->pgame_scan_wg + 0];
		k->pgame_n_env_edges = scan_l2[4 * k->pgame_scan_wg + 1];

		// Shrink degree and scan scratch buffers
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_count_sys_deg, "sys_deg",     k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root,     "env_deg",     k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_scan_l0,       "scan_l1_buf", k->memReport), 4);

		// Allocate exact-sized compact CSR edge arrays
		const size_t sysE = std::max<size_t>(1, k->pgame_n_sys_edges);
		const size_t envE = std::max<size_t>(1, k->pgame_n_env_edges);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_fill_sys_csr, "sys_succs_node",  k->memReport), sysE * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_fill_sys_csr, "sys_succs_color", k->memReport), sysE * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_fill_sys_csr, "sys_output_u",    k->memReport), sysE * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_fill_env_csr, "env_succs_node",  k->memReport), envE * sizeof(uint32_t));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_fill_env_csr, "env_input_x",     k->memReport), envE * sizeof(uint32_t));

		k->spTaskPgFillSysCsr->setNdRangeGlobal(cl::NDRange(std::max<size_t>(1, k->pgame_n_sys_nodes), 1, 1));
		k->spTaskPgFillEnvCsr->setNdRangeGlobal(cl::NDRange(std::max<size_t>(1, k->pgame_n_env_nodes), 1, 1));
		return 0;
	}

	size_t pgame_host_finish_construct(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		// Shrink dense BFS ID lookup tables before solver allocates distance buffers
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_maps, "sys_id_map",   k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_maps, "env_id_map",   k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_init_root, "sys_node_qx",  k->memReport), 4);
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_pg_bfs_sys,   "env_node_qxu", k->memReport), 4);

		pfacesTerminal::showInfoMessage(
			std::string("construct_pgame: The PGame has ") +
			std::to_string(k->pgame_n_env_nodes) + std::string(" model nodes, ") +
			std::to_string(k->pgame_n_env_edges) + std::string(" model edges, ") +
			std::to_string(k->pgame_n_sys_nodes) + std::string(" controller nodes, and ") +
			std::to_string(k->pgame_n_sys_edges) + std::string(" controller edges. [pFaces OpenCL, ") +
			std::to_string(k->pgame_bfs_levels) + std::string(" BFS levels]"));
		return 0;
	}

	/* =====================================================================
	 * Kernel initialization, memory setup, and instruction scheduling
	 * ===================================================================== */
	void pFacesOmega::init_construct_pgame() {
		// Select pure-pFaces OpenCL GPU parity game engine by default; allow CPU reference oracle via env var
		const char* cpu_ref_env = std::getenv("OMEGA_USE_CPU_REFERENCE");
		use_gpu_pgame = !(cpu_ref_env != nullptr && std::string(cpu_ref_env) == "1");

		// Create the specs wrapper (DPA)
		std::string ltl_formula = m_spCfg->readConfigValueString("specifications.ltl_formula");
		std::string dpa_file = m_spCfg->readConfigValueString("specifications.dpa_file");
		bool write_dpa = m_spCfg->readConfigValueBool("specifications.write_dpa");
		std::string save_dpa_file =
			pfacesFileIO::getFileDirectoryPath(m_spCfg->getConfigFilePath()) +
			m_spCfg->readConfigValueString("project_name") +
			std::string(".dpa");

		if (!dpa_file.empty() && !ltl_formula.empty())
			throw std::runtime_error("pFacesOmega::init_construct_pgame: you have to provide either dpa_file or ltl_formula as specification but not both at the same time.");

		pfacesTimer tmr_dpa;
		tmr_dpa.tic();

		if (!ltl_formula.empty())
			pSymSpec = std::make_shared<SymSpec<L_x_func_t, L_u_func_t>>(x_aps, u_aps, ltl_formula, L_x, L_u);
		else if (!dpa_file.empty())
			pSymSpec = std::make_shared<SymSpec<L_x_func_t, L_u_func_t>>(dpa_file, L_x, L_u);
		else
			throw std::runtime_error("pFacesOmega::init_construct_pgame: no valid specification is provided in the config file.");

		auto time_dpa = tmr_dpa.toc();
		if (write_dpa) {
			pSymSpec->dpa.writeToFile(save_dpa_file);
		}

		pfacesTerminal::showInfoMessage(
			std::string("The DPA is constructed in ") +
			std::to_string(time_dpa.count()) +
			std::string(" seconds and it has ") +
			std::to_string(pSymSpec->count_DPA_states()) +
			std::string(" states. "));

		if (!use_gpu_pgame) {
			pSymModel = std::make_shared<SymModel<post_func_t>>(x_symbols, u_symbols, initial_states, get_sym_posts);
			pParityGame = std::make_shared<PGame<post_func_t, L_x_func_t, L_u_func_t>>(*pSymSpec, *pSymModel);
			return;
		}

		// Extract DPA metadata & compact symbolic decision tree
		const TotalDPA& dpa = pSymSpec->dpa;
		const auto& dtree = dpa.getDecisionTree();
		pgame_n_q = static_cast<uint32_t>(dpa.getStatesCount());
		pgame_n_letters = static_cast<uint32_t>(dpa.getLettersCount());
		pgame_parity = (pSymSpec->dpa.getParity() == strix_aut::Parity::ODD) ? 1 : 0;
		pgame_n_colors_orig = static_cast<uint32_t>(pSymSpec->dpa.getMaxColor()) + 1u;

		const auto& flat_is_top    = dpa.getFlatIsTop();
		const auto& flat_is_bottom = dpa.getFlatIsBottom();

		pgame_trivial_top    = (pgame_n_q > 0 && flat_is_top[0] != 0);
		pgame_trivial_bottom = (pgame_n_q > 0 && flat_is_bottom[0] != 0);

		pgame_unique_init.clear();
		{
			std::unordered_set<uint32_t> seen;
			for (symbolic_t s : initial_states) {
				uint32_t su = static_cast<uint32_t>(s);
				if (seen.insert(su).second) {
					pgame_unique_init.push_back(su);
				}
			}
		}

		const size_t n_init_alloc   = std::max<size_t>(1, pgame_unique_init.size());
		const size_t n_dpa_states   = std::max<size_t>(1, flat_is_top.size());
		const size_t n_tree_nodes3  = std::max<size_t>(3, dtree.node_var.size() * 3);
		const size_t n_tree_leaves  = std::max<size_t>(1, dtree.leaf_succ.size());
		const size_t scan_l2_len    = 4 * pgame_scan_wg + 4;

		// Register pFaces kernel functions for parity game construction
		// Dynamic buffers have baseTypeMultiple = 0 (allocated at runtime via resizePoolBuffer + UPDATE_KERNEL_FUNC_ARG)
		func_infos_construct_pgame = {
			{ fn_pg_init_maps, {
				std::make_tuple("pg_cfg",     sizeof(cl_uint), static_cast<size_t>(PG_CFG_LEN)),
				std::make_tuple("sys_id_map", sizeof(cl_uint), 0),
				std::make_tuple("env_id_map", sizeof(cl_uint), 0)
			}},
			{ fn_pg_init_root, {
				std::make_tuple("pg_cfg",      sizeof(cl_uint), 0),
				std::make_tuple("init_states", sizeof(cl_uint), n_init_alloc),
				std::make_tuple("sys_id_map",  sizeof(cl_uint), 0),
				std::make_tuple("sys_node_qx", sizeof(cl_uint), 0),
				std::make_tuple("sys_front_a", sizeof(cl_uint), 0),
				std::make_tuple("env_deg",     sizeof(cl_uint), 0),
				std::make_tuple("pg_counts",   sizeof(cl_uint), 4)
			}},
			{ fn_pg_bfs_sys, {
				std::make_tuple("pg_cfg",         sizeof(cl_uint),  0),
				std::make_tuple("sys_front_a",    sizeof(cl_uint),  0),
				std::make_tuple("sys_front_b",    sizeof(cl_uint),  0),
				std::make_tuple("sys_node_qx",    sizeof(cl_uint),  0),
				std::make_tuple("x_aps_bags",     sizeof(cl_uint),  0),
				std::make_tuple("u_aps_bags",     sizeof(cl_uint),  0),
				std::make_tuple("dpa_tree_roots", sizeof(cl_int),   n_dpa_states),
				std::make_tuple("dpa_tree_nodes", sizeof(cl_int),   n_tree_nodes3),
				std::make_tuple("dpa_leaf_succ",  sizeof(cl_uint),  n_tree_leaves),
				std::make_tuple("dpa_is_top",     sizeof(cl_uchar), n_dpa_states),
				std::make_tuple("dpa_is_bottom",  sizeof(cl_uchar), n_dpa_states),
				std::make_tuple("env_id_map",     sizeof(cl_uint),  0),
				std::make_tuple("env_node_qxu",   sizeof(cl_ulong), 0),
				std::make_tuple("env_front",      sizeof(cl_uint),  0),
				std::make_tuple("pg_counts",      sizeof(cl_uint),  0)
			}},
			{ fn_pg_bfs_env, {
				std::make_tuple("pg_cfg",        sizeof(cl_uint),       0),
				std::make_tuple("env_front",     sizeof(cl_uint),       0),
				std::make_tuple("env_node_qxu",  sizeof(cl_ulong),      0),
				std::make_tuple("xu_posts_bags", size_struct_xu_posts,  0),
				std::make_tuple("pg_grid_real",  sizeof(concrete_t),    3 * x_dim),
				std::make_tuple("pg_grid_int",   sizeof(cl_uint),       2 * x_dim),
				std::make_tuple("sys_id_map",    sizeof(cl_uint),       0),
				std::make_tuple("sys_node_qx",   sizeof(cl_uint),       0),
				std::make_tuple("sys_front_a",   sizeof(cl_uint),       0),
				std::make_tuple("sys_front_b",   sizeof(cl_uint),       0),
				std::make_tuple("env_deg",       sizeof(cl_uint),       0),
				std::make_tuple("pg_counts",     sizeof(cl_uint),       0)
			}},
			{ fn_pg_count_sys_deg, {
				std::make_tuple("pg_cfg",         sizeof(cl_uint),  0),
				std::make_tuple("sys_node_qx",    sizeof(cl_uint),  0),
				std::make_tuple("x_aps_bags",     sizeof(cl_uint),  0),
				std::make_tuple("u_aps_bags",     sizeof(cl_uint),  0),
				std::make_tuple("dpa_tree_roots", sizeof(cl_int),   0),
				std::make_tuple("dpa_tree_nodes", sizeof(cl_int),   0),
				std::make_tuple("dpa_leaf_succ",  sizeof(cl_uint),  0),
				std::make_tuple("dpa_is_bottom",  sizeof(cl_uchar), 0),
				std::make_tuple("sys_deg",        sizeof(cl_uint),  0)
			}},
			{ fn_pg_scan_l0, {
				std::make_tuple("pg_cfg",          sizeof(cl_uint), 0),
				std::make_tuple("sys_deg",         sizeof(cl_uint), 0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint), 0),
				std::make_tuple("env_deg",         sizeof(cl_uint), 0),
				std::make_tuple("env_succs_begin", sizeof(cl_uint), 0),
				std::make_tuple("scan_l1_buf",     sizeof(cl_uint), 0)
			}},
			{ fn_pg_scan_l1, {
				std::make_tuple("pg_cfg",      sizeof(cl_uint), 0),
				std::make_tuple("scan_l1_buf", sizeof(cl_uint), 0),
				std::make_tuple("scan_l2_buf", sizeof(cl_uint), scan_l2_len)
			}},
			{ fn_pg_scan_l2, {
				std::make_tuple("pg_cfg",      sizeof(cl_uint), 0),
				std::make_tuple("scan_l2_buf", sizeof(cl_uint), 0)
			}},
			{ fn_pg_scan_add, {
				std::make_tuple("pg_cfg",          sizeof(cl_uint), 0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint), 0),
				std::make_tuple("env_succs_begin", sizeof(cl_uint), 0),
				std::make_tuple("scan_l1_buf",     sizeof(cl_uint), 0),
				std::make_tuple("scan_l2_buf",     sizeof(cl_uint), 0)
			}},
			{ fn_pg_fill_sys_csr, {
				std::make_tuple("pg_cfg",          sizeof(cl_uint),  0),
				std::make_tuple("sys_node_qx",     sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint),  0),
				std::make_tuple("x_aps_bags",      sizeof(cl_uint),  0),
				std::make_tuple("u_aps_bags",      sizeof(cl_uint),  0),
				std::make_tuple("dpa_tree_roots",  sizeof(cl_int),   0),
				std::make_tuple("dpa_tree_nodes",  sizeof(cl_int),   0),
				std::make_tuple("dpa_leaf_succ",   sizeof(cl_uint),  0),
				std::make_tuple("dpa_leaf_color",  sizeof(cl_uint),  n_tree_leaves),
				std::make_tuple("dpa_is_top",      sizeof(cl_uchar), 0),
				std::make_tuple("dpa_is_bottom",   sizeof(cl_uchar), 0),
				std::make_tuple("env_id_map",      sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_node",  sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_color", sizeof(cl_uint),  0),
				std::make_tuple("sys_output_u",    sizeof(cl_uint),  0)
			}},
			{ fn_pg_fill_env_csr, {
				std::make_tuple("pg_cfg",          sizeof(cl_uint),      0),
				std::make_tuple("init_states",     sizeof(cl_uint),      0),
				std::make_tuple("env_node_qxu",    sizeof(cl_ulong),     0),
				std::make_tuple("env_succs_begin", sizeof(cl_uint),      0),
				std::make_tuple("xu_posts_bags",   size_struct_xu_posts, 0),
				std::make_tuple("pg_grid_real",    sizeof(concrete_t),   0),
				std::make_tuple("pg_grid_int",     sizeof(cl_uint),      0),
				std::make_tuple("sys_id_map",      sizeof(cl_uint),      0),
				std::make_tuple("env_succs_node",  sizeof(cl_uint),      0),
				std::make_tuple("env_input_x",     sizeof(cl_uint),      0)
			}}
		};
	}

	void pFacesOmega::init_mem_construct_pgame() {
		const TotalDPA& dpa = pSymSpec->dpa;
		const auto& dtree = dpa.getDecisionTree();
		const auto& flat_is_top    = dpa.getFlatIsTop();
		const auto& flat_is_bottom = dpa.getFlatIsBottom();

		// init_states
		{
			uint32_t* p = reinterpret_cast<uint32_t*>(
				dataPool[getBufferIndex(fn_pg_init_root, "init_states", memReport)].first);
			if (pgame_unique_init.empty()) {
				p[0] = 0u;
			} else {
				std::memcpy(p, pgame_unique_init.data(), pgame_unique_init.size() * sizeof(uint32_t));
			}
		}

		// Compact symbolic DPA decision tree buffers
		if (!dtree.state_roots.empty()) {
			std::memcpy(dataPool[getBufferIndex(fn_pg_bfs_sys, "dpa_tree_roots", memReport)].first,
			            dtree.state_roots.data(), dtree.state_roots.size() * sizeof(int32_t));
		}
		{
			int32_t* pn = reinterpret_cast<int32_t*>(
				dataPool[getBufferIndex(fn_pg_bfs_sys, "dpa_tree_nodes", memReport)].first);
			if (dtree.node_var.empty()) {
				pn[0] = 0; pn[1] = -1; pn[2] = -1;
			} else {
				for (size_t i = 0; i < dtree.node_var.size(); ++i) {
					pn[i * 3 + 0] = dtree.node_var[i];
					pn[i * 3 + 1] = dtree.node_lo[i];
					pn[i * 3 + 2] = dtree.node_hi[i];
				}
			}
		}
		if (!dtree.leaf_succ.empty()) {
			std::memcpy(dataPool[getBufferIndex(fn_pg_bfs_sys, "dpa_leaf_succ", memReport)].first,
			            dtree.leaf_succ.data(), dtree.leaf_succ.size() * sizeof(uint32_t));
			std::memcpy(dataPool[getBufferIndex(fn_pg_fill_sys_csr, "dpa_leaf_color", memReport)].first,
			            dtree.leaf_color.data(), dtree.leaf_color.size() * sizeof(uint32_t));
		}
		if (!flat_is_top.empty()) {
			std::memcpy(dataPool[getBufferIndex(fn_pg_bfs_sys, "dpa_is_top", memReport)].first,
			            flat_is_top.data(), flat_is_top.size() * sizeof(uint8_t));
		}
		if (!flat_is_bottom.empty()) {
			std::memcpy(dataPool[getBufferIndex(fn_pg_bfs_sys, "dpa_is_bottom", memReport)].first,
			            flat_is_bottom.data(), flat_is_bottom.size() * sizeof(uint8_t));
		}

		// Grid metadata: pg_grid_real = [x_lb, x_ub, x_qs], pg_grid_int = [x_widths, x_strides]
		{
			concrete_t* pr = reinterpret_cast<concrete_t*>(
				dataPool[getBufferIndex(fn_pg_bfs_env, "pg_grid_real", memReport)].first);
			for (size_t d = 0; d < x_dim; ++d) {
				pr[d]             = x_lb[d];
				pr[x_dim + d]     = x_ub[d];
				pr[2 * x_dim + d] = x_qs[d];
			}

			uint32_t* pi = reinterpret_cast<uint32_t*>(
				dataPool[getBufferIndex(fn_pg_bfs_env, "pg_grid_int", memReport)].first);
			uint32_t stride = 1u;
			for (size_t d = 0; d < x_dim; ++d) {
				pi[d] = static_cast<uint32_t>(x_widths[d]);
				pi[x_dim + d] = stride;
				stride *= static_cast<uint32_t>(x_widths[d]);
			}
		}

		// Zero scan_l2_buf
		{
			uint32_t* s2 = reinterpret_cast<uint32_t*>(
				dataPool[getBufferIndex(fn_pg_scan_l1, "scan_l2_buf", memReport)].first);
			std::fill_n(s2, 4 * pgame_scan_wg + 4, 0u);
		}
	}

	void pFacesOmega::add_func_construct_pgame(
		std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
		pfacesParallelProgram& parallelProgram
	) {
		const cl::Device& dev = parallelProgram.getTargetDevices()[0];
		const bool multiDev = parallelProgram.countTargetDevices() > 1;

		auto instrMsg = std::make_shared<pfacesInstruction>();
		instrMsg->setAsMessage("Constructing the parity game ... ");
		instrList.push_back(instrMsg);

		if (!use_gpu_pgame) {
			auto syncCpu = std::make_shared<pfacesInstruction>();
			syncCpu->setAsBlockingSyncPoint();
			instrList.push_back(syncCpu);

			auto hostCpu = std::make_shared<pfacesInstruction>();
			hostCpu->setAsHostFunction(construct_pgame_cpu, "construct_pgame_cpu");
			instrList.push_back(hostCpu);
			return;
		}

		// If multi-device gathered x_aps/u_aps/xu_posts into host memory, push assembled buffers to Device 0
		if (multiDev && !parallelProgram.m_useHostMemory) {
			if (!dont_discover_x_aps) {
				addWriteBuf(instrList, dev, *this, discover_x_aps_func_name, discover_x_aps_arg_names[0]);
			}
			if (!dont_discover_u_aps) {
				addWriteBuf(instrList, dev, *this, discover_u_aps_func_name, discover_u_aps_arg_names[0]);
			}
			addWriteBuf(instrList, dev, *this, construct_symmodel_func_name, construct_symmodel_arg_names[0]);
		}

		// Sync prior stage & prepare BFS buffers on host
		auto syncStart = std::make_shared<pfacesInstruction>();
		syncStart->setAsBlockingSyncPoint();
		instrList.push_back(syncStart);

		auto instrPrepInit = std::make_shared<pfacesInstruction>();
		instrPrepInit->setAsHostFunction(pgame_host_prepare_init, "pgame_prepare_init");
		instrList.push_back(instrPrepInit);

		auto instrSkipTrivial = std::make_shared<pfacesInstruction>();
		instrSkipTrivial->setAsJumpNe(0); // patched to L_construct_done
		instrList.push_back(instrSkipTrivial);

		// Create & bind dynamic BFS buffers via pFaces VM
		addUpdateArg(instrList, *this, fn_pg_init_maps, "sys_id_map");
		addUpdateArg(instrList, *this, fn_pg_init_maps, "env_id_map");
		addUpdateArg(instrList, *this, fn_pg_init_root, "sys_node_qx");
		addUpdateArg(instrList, *this, fn_pg_init_root, "sys_front_a");
		addUpdateArg(instrList, *this, fn_pg_init_root, "env_deg");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,   "sys_front_b");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,   "env_node_qxu");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,   "env_front");

		// Upload static config/DPA/grid inputs to device
		addWriteBuf(instrList, dev, *this, fn_pg_init_maps, "pg_cfg");
		addWriteBuf(instrList, dev, *this, fn_pg_init_root, "pg_counts");
		if (!parallelProgram.m_useHostMemory) {
			addWriteBuf(instrList, dev, *this, fn_pg_init_root,    "init_states");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_sys,      "dpa_tree_roots");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_sys,      "dpa_tree_nodes");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_sys,      "dpa_leaf_succ");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_sys,      "dpa_is_top");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_sys,      "dpa_is_bottom");
			addWriteBuf(instrList, dev, *this, fn_pg_fill_sys_csr, "dpa_leaf_color");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_env,      "pg_grid_real");
			addWriteBuf(instrList, dev, *this, fn_pg_bfs_env,      "pg_grid_int");
		}

		// Initialize dense ID maps & seed initial frontier on device
		addExecTask(instrList, dev, *this, fn_pg_init_maps, spTaskPgInitMaps);
		addExecTask(instrList, dev, *this, fn_pg_init_root, spTaskPgInitRoot);
		addReadBuf(instrList, dev, *this, fn_pg_init_root, "pg_counts");

		// --- Level-synchronous GPU frontier BFS loop ---
		const size_t idxBfsLoopHead = instrList.size();
		auto syncBfsHead = std::make_shared<pfacesInstruction>();
		syncBfsHead->setAsBlockingSyncPoint();
		instrList.push_back(syncBfsHead);

		auto instrBfsPrepSys = std::make_shared<pfacesInstruction>();
		instrBfsPrepSys->setAsHostFunction(pgame_host_bfs_prepare_sys, "pgame_bfs_prepare_sys");
		instrList.push_back(instrBfsPrepSys);

		auto instrExitBfs1 = std::make_shared<pfacesInstruction>();
		instrExitBfs1->setAsJumpNe(0); // patched to idxBfsDone
		instrList.push_back(instrExitBfs1);

		addWriteBuf(instrList, dev, *this, fn_pg_init_maps, "pg_cfg");
		addWriteBuf(instrList, dev, *this, fn_pg_init_root, "pg_counts");
		addExecTask(instrList, dev, *this, fn_pg_bfs_sys, spTaskPgBfsSys);
		addReadBuf(instrList, dev, *this, fn_pg_init_root, "pg_counts");

		auto syncBfsMid = std::make_shared<pfacesInstruction>();
		syncBfsMid->setAsBlockingSyncPoint();
		instrList.push_back(syncBfsMid);

		auto instrBfsPrepEnv = std::make_shared<pfacesInstruction>();
		instrBfsPrepEnv->setAsHostFunction(pgame_host_bfs_prepare_env, "pgame_bfs_prepare_env");
		instrList.push_back(instrBfsPrepEnv);

		auto instrExitBfs2 = std::make_shared<pfacesInstruction>();
		instrExitBfs2->setAsJumpNe(0); // patched to idxBfsDone
		instrList.push_back(instrExitBfs2);

		addWriteBuf(instrList, dev, *this, fn_pg_init_maps, "pg_cfg");
		addExecTask(instrList, dev, *this, fn_pg_bfs_env, spTaskPgBfsEnv);
		addReadBuf(instrList, dev, *this, fn_pg_init_root, "pg_counts");

		auto instrLoopBack = std::make_shared<pfacesInstruction>();
		instrLoopBack->setAsJumpUnconditional(idxBfsLoopHead);
		instrList.push_back(instrLoopBack);

		// --- Post-BFS: degree count & fused dual-array 3-level Blelloch prefix-sum ---
		const size_t idxBfsDone = instrList.size();
		instrExitBfs1->setAsJumpNe(idxBfsDone);
		instrExitBfs2->setAsJumpNe(idxBfsDone);

		auto syncBfsDone = std::make_shared<pfacesInstruction>();
		syncBfsDone->setAsBlockingSyncPoint();
		instrList.push_back(syncBfsDone);

		auto instrPrepScan = std::make_shared<pfacesInstruction>();
		instrPrepScan->setAsHostFunction(pgame_host_prepare_scan, "pgame_prepare_scan");
		instrList.push_back(instrPrepScan);

		// Release frontiers & allocate degree/CSR-offset/scan buffers
		addUpdateArg(instrList, *this, fn_pg_init_root,     "sys_front_a");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,       "sys_front_b");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,       "env_front");
		addUpdateArg(instrList, *this, fn_pg_count_sys_deg, "sys_deg");
		addUpdateArg(instrList, *this, fn_pg_scan_l0,       "sys_succs_begin");
		addUpdateArg(instrList, *this, fn_pg_scan_l0,       "env_succs_begin");
		addUpdateArg(instrList, *this, fn_pg_scan_l0,       "scan_l1_buf");

		addWriteBuf(instrList, dev, *this, fn_pg_init_maps, "pg_cfg");

		const cl::NDRange scanLocal(pgame_scan_wg, 1, 1);
		addExecTask(instrList, dev, *this, fn_pg_count_sys_deg, spTaskPgCountSysDeg);
		addExecTask(instrList, dev, *this, fn_pg_scan_l0,       spTaskPgScanL0,  scanLocal);
		addExecTask(instrList, dev, *this, fn_pg_scan_l1,       spTaskPgScanL1,  scanLocal);
		addExecTask(instrList, dev, *this, fn_pg_scan_l2,       spTaskPgScanL2,  scanLocal);
		addExecTask(instrList, dev, *this, fn_pg_scan_add,      spTaskPgScanAdd, scanLocal);
		addReadBuf(instrList, dev, *this, fn_pg_scan_l1, "scan_l2_buf");

		auto syncAfterScan = std::make_shared<pfacesInstruction>();
		syncAfterScan->setAsBlockingSyncPoint();
		instrList.push_back(syncAfterScan);

		// --- 1-pass CSR edge materialization ---
		auto instrPrepCsr = std::make_shared<pfacesInstruction>();
		instrPrepCsr->setAsHostFunction(pgame_host_prepare_csr_fill, "pgame_prepare_csr_fill");
		instrList.push_back(instrPrepCsr);

		addUpdateArg(instrList, *this, fn_pg_count_sys_deg, "sys_deg");
		addUpdateArg(instrList, *this, fn_pg_init_root,     "env_deg");
		addUpdateArg(instrList, *this, fn_pg_scan_l0,       "scan_l1_buf");
		addUpdateArg(instrList, *this, fn_pg_fill_sys_csr,  "sys_succs_node");
		addUpdateArg(instrList, *this, fn_pg_fill_sys_csr,  "sys_succs_color");
		addUpdateArg(instrList, *this, fn_pg_fill_sys_csr,  "sys_output_u");
		addUpdateArg(instrList, *this, fn_pg_fill_env_csr,  "env_succs_node");
		addUpdateArg(instrList, *this, fn_pg_fill_env_csr,  "env_input_x");

		addExecTask(instrList, dev, *this, fn_pg_fill_sys_csr, spTaskPgFillSysCsr);
		addExecTask(instrList, dev, *this, fn_pg_fill_env_csr, spTaskPgFillEnvCsr);

		auto syncFinish = std::make_shared<pfacesInstruction>();
		syncFinish->setAsBlockingSyncPoint();
		instrList.push_back(syncFinish);

		auto instrFinish = std::make_shared<pfacesInstruction>();
		instrFinish->setAsHostFunction(pgame_host_finish_construct, "pgame_finish_construct");
		instrList.push_back(instrFinish);

		// Free dense BFS lookup tables on GPU before solver begins
		addUpdateArg(instrList, *this, fn_pg_init_maps, "sys_id_map");
		addUpdateArg(instrList, *this, fn_pg_init_maps, "env_id_map");
		addUpdateArg(instrList, *this, fn_pg_init_root, "sys_node_qx");
		addUpdateArg(instrList, *this, fn_pg_bfs_sys,   "env_node_qxu");

		const size_t idxConstructDone = instrList.size();
		instrSkipTrivial->setAsJumpNe(idxConstructDone);
	}
}
