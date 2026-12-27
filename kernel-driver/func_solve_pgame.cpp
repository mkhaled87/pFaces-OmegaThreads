/*
 * func_solve_pgame.cpp
 *
 *  Created on: 10.09.2020
 *      Author: M. Khaled
 *  Refactored: Pure pFaces VM data-parallel OpenCL Parity Game Strategy
 *              Iteration + adaptively-batched dirty-flag Bellman-Ford solver.
 */

#include "omega.h"
#include <algorithm>
#include <cstring>

namespace pFacesOmegaKernels {

	/* Kernel function names (must match omega.mem & omega_pgame_solve.cl) */
	static const std::string fn_ps_zero_u32     = "pgsolve_zero_u32";
	static const std::string fn_ps_count_colors = "pgsolve_count_colors";
	static const std::string fn_ps_remap_colors = "pgsolve_remap_colors";
	static const std::string fn_ps_init_state   = "pgsolve_init_state";
	static const std::string fn_ps_bf_init_sys  = "pgsolve_bf_init_sys";
	static const std::string fn_ps_bf_init_env  = "pgsolve_bf_init_env";
	static const std::string fn_ps_bf_sys_iter  = "pgsolve_bf_sys_iter";
	static const std::string fn_ps_bf_env_iter  = "pgsolve_bf_env_iter";
	static const std::string fn_ps_si_sys       = "pgsolve_si_sys";
	static const std::string fn_ps_si_env       = "pgsolve_si_env";
	static const std::string fn_ps_update_env   = "pgsolve_update_env_nodes";
	static const std::string fn_ps_update_sys   = "pgsolve_update_sys_nodes";

	namespace {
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

		inline void addExecSharedTask(
			std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
			const cl::Device& dev,
			const pFacesOmega& k,
			const std::string& fn,
			const std::shared_ptr<pfacesDeviceExecuteTask>& taskHandle
		) {
			const size_t fIdx = k.getKernelFunctionIndex(fn);
			const size_t nArgs = k.getKernelFunction(fIdx).countArguments();
			auto job = std::make_shared<pfacesDeviceExecuteJob>(dev);
			job->setKernelFunctionIdx(static_cast<int>(fIdx), nArgs);
			job->addTask(taskHandle);
			auto instr = std::make_shared<pfacesInstruction>();
			instr->setAsDeviceExecute(job);
			instrList.push_back(instr);
		}
	}

	/* =====================================================================
	 * CPU Reference Oracle (OMEGA_USE_CPU_REFERENCE=1)
	 * ===================================================================== */
	size_t solve_pgame_cpu(void* pPackedKernel, void* pPackedParallelProgram) {
		(void)pPackedParallelProgram;
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		k->pParityGameSolver->solve();
		strix_aut::Player winner = k->pParityGameSolver->getWinner();

		if (winner == strix_aut::Player::SYS_PLAYER) {
			pfacesTerminal::showInfoMessage("solve_pgame: A controller is found !");
			k->is_realizable = true;
			return 0;
		} else {
			pfacesTerminal::showInfoMessage("solve_pgame: A controller is not found !");
			k->is_realizable = false;
			return 1;
		}
	}

	/* =====================================================================
	 * Pure pFaces VM Host Coordination Callbacks (ZERO direct OpenCL calls!)
	 * ===================================================================== */
	size_t pgsolve_host_prepare_colors(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		k->pgame_winner = strix_aut::Player::UNKNOWN_PLAYER;
		k->pgame_si_iters = 0u;
		k->pgame_bf_sweeps = 0u;

		if (k->pgame_trivial_top) {
			k->pgame_winner = strix_aut::Player::SYS_PLAYER;
			return 1; // skip solver kernels
		}
		if (k->pgame_trivial_bottom || k->pgame_n_sys_edges == 0u) {
			k->pgame_winner = strix_aut::Player::ENV_PLAYER;
			return 1; // skip solver kernels
		}

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		std::fill_n(cfg, static_cast<size_t>(PS_CFG_LEN), 0u);
		cfg[PS_CFG_N_SYS]       = k->pgame_n_sys_nodes;
		cfg[PS_CFG_N_ENV]       = k->pgame_n_env_nodes;
		cfg[PS_CFG_N_SYS_EDGES] = k->pgame_n_sys_edges;
		cfg[PS_CFG_N_COLORS]    = k->pgame_n_colors_orig;
		cfg[PS_CFG_PARITY]      = static_cast<uint32_t>(k->pgame_parity);
		cfg[PS_CFG_PLAYER]      = 1u;
		cfg[PS_CFG_FORCE_ALL]   = 1u;

		uint32_t* cbuf = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "color_buf", k->memReport)].first);
		std::fill_n(cbuf, std::max<size_t>(1, k->pgame_n_colors_orig), 0u);

		const size_t eRange = std::max<size_t>(1, k->pgame_n_sys_edges);
		k->spTaskPsCountColors->setNdRangeGlobal(cl::NDRange(eRange, 1, 1));
		k->spTaskPsRemapColors->setNdRangeGlobal(cl::NDRange(eRange, 1, 1));
		return 0;
	}

	size_t pgsolve_host_after_colors(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		uint32_t* cbuf = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "color_buf", k->memReport)].first);
		std::vector<uint32_t> color_map(k->pgame_n_colors_orig, 0u);
		uint32_t cur_color = 0u;
		for (uint32_t c = 0u; c < k->pgame_n_colors_orig; ++c) {
			if (cbuf[c] != 0u) {
				if ((c % 2u) != (cur_color % 2u)) {
					cur_color++;
				}
				color_map[c] = cur_color;
			}
		}
		k->pgame_n_colors_reduced = cur_color + 1u;
		std::memcpy(cbuf, color_map.data(), color_map.size() * sizeof(uint32_t));

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		cfg[PS_CFG_N_COLORS] = k->pgame_n_colors_reduced;

		// Allocate exact-sized dynamic solver buffers
		const size_t nSys = std::max<size_t>(1, k->pgame_n_sys_nodes);
		const size_t nEnv = std::max<size_t>(1, k->pgame_n_env_nodes);
		const size_t nSysE = std::max<size_t>(1, k->pgame_n_sys_edges);
		const size_t nCol = static_cast<size_t>(k->pgame_n_colors_reduced);

		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_init_state,  "sys_winner",   k->memReport), nSys * sizeof(cl_char));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_init_state,  "env_winner",   k->memReport), nEnv * sizeof(cl_char));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_init_state,  "sys_strategy", k->memReport), nSysE * sizeof(cl_uchar));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_init_state,  "env_strategy", k->memReport), nEnv * sizeof(cl_uint));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_bf_init_sys, "sys_dist",     k->memReport), nSys * nCol * sizeof(cl_int));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_bf_init_sys, "sys_dirty",    k->memReport), nSys * sizeof(cl_uchar));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_bf_init_env, "env_dist",     k->memReport), nEnv * nCol * sizeof(cl_int));
		k->resizePoolBuffer(*prog, k->getBufferIndex(fn_ps_bf_init_env, "env_dirty",    k->memReport), nEnv * sizeof(cl_uchar));

		const size_t initStateRange = std::max({nSys, nEnv, nSysE});
		k->spTaskPsInitState->setNdRangeGlobal(cl::NDRange(initStateRange, 1, 1));
		k->spTaskPsSysNodes->setNdRangeGlobal(cl::NDRange(nSys, 1, 1));
		k->spTaskPsEnvNodes->setNdRangeGlobal(cl::NDRange(nEnv, 1, 1));

		k->pgame_max_batch = (k->pgame_n_env_nodes < 500000u)
			? static_cast<uint32_t>(PG_BF_MAX_UNROLL)
			: 8u;
		return 0;
	}

	size_t pgsolve_host_si_begin_sys(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		cfg[PS_CFG_PLAYER]    = 1u;
		cfg[PS_CFG_FORCE_ALL] = 1u;
		k->pgame_si_iters++;
		k->pgame_bf_sweeps++;
		return 0;
	}

	size_t pgsolve_host_si_begin_env(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		cfg[PS_CFG_PLAYER]    = static_cast<uint32_t>(-1);
		cfg[PS_CFG_FORCE_ALL] = 1u;
		k->pgame_si_iters++;
		k->pgame_bf_sweeps++;
		return 0;
	}

	size_t pgsolve_host_bf_after_sweep0_sys(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* status = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_zero_u32, "ps_status", k->memReport)].first);
		if (status[0] == 0u) {
			return 1; // converged after sweep 0
		}

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		cfg[PS_CFG_FORCE_ALL] = 0u;
		k->pgame_cur_batch = 2u;
		k->spInstrBfBatchJumpSys->setAsJumpUnconditional(
			k->bfSweepEntryIdxSys[PG_BF_MAX_UNROLL - k->pgame_cur_batch]);
		k->pgame_bf_sweeps += k->pgame_cur_batch;
		return 0;
	}

	size_t pgsolve_host_bf_after_sweep0_env(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* status = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_zero_u32, "ps_status", k->memReport)].first);
		if (status[0] == 0u) {
			return 1; // converged after sweep 0
		}

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_count_colors, "ps_cfg", k->memReport)].first);
		cfg[PS_CFG_FORCE_ALL] = 0u;
		k->pgame_cur_batch = 2u;
		k->spInstrBfBatchJumpEnv->setAsJumpUnconditional(
			k->bfSweepEntryIdxEnv[PG_BF_MAX_UNROLL - k->pgame_cur_batch]);
		k->pgame_bf_sweeps += k->pgame_cur_batch;
		return 0;
	}

	size_t pgsolve_host_bf_check_batch_sys(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* status = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_zero_u32, "ps_status", k->memReport)].first);
		if (status[0] == 0u) {
			return 0; // BF fixpoint reached
		}

		k->pgame_cur_batch = std::min<uint32_t>(k->pgame_max_batch, k->pgame_cur_batch * 2u);
		k->spInstrBfBatchJumpSys->setAsJumpUnconditional(
			k->bfSweepEntryIdxSys[PG_BF_MAX_UNROLL - k->pgame_cur_batch]);
		k->pgame_bf_sweeps += k->pgame_cur_batch;
		return 1; // continue BF batches
	}

	size_t pgsolve_host_bf_check_batch_env(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* status = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_zero_u32, "ps_status", k->memReport)].first);
		if (status[0] == 0u) {
			return 0; // BF fixpoint reached
		}

		k->pgame_cur_batch = std::min<uint32_t>(k->pgame_max_batch, k->pgame_cur_batch * 2u);
		k->spInstrBfBatchJumpEnv->setAsJumpUnconditional(
			k->bfSweepEntryIdxEnv[PG_BF_MAX_UNROLL - k->pgame_cur_batch]);
		k->pgame_bf_sweeps += k->pgame_cur_batch;
		return 1; // continue BF batches
	}

	size_t pgsolve_host_si_check_continue(void* pPackedKernel, void* pPackedParallelProgram) {
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		const uint32_t* status = reinterpret_cast<const uint32_t*>(
			prog->m_dataPool[k->getBufferIndex(fn_ps_zero_u32, "ps_status", k->memReport)].first);
		const uint32_t si_changed = status[0];
		const int32_t init_w = static_cast<int32_t>(status[1]);
		if (init_w == 1) {
			k->pgame_winner = strix_aut::Player::SYS_PLAYER;
		} else if (init_w == -1) {
			k->pgame_winner = strix_aut::Player::ENV_PLAYER;
		}
		return (si_changed != 0u && k->pgame_winner == strix_aut::Player::UNKNOWN_PLAYER) ? 1 : 0;
	}

	size_t pgsolve_host_check_skip_env(void* pPackedKernel, void* pPackedParallelProgram) {
		(void)pPackedParallelProgram;
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		return (k->pgame_winner != strix_aut::Player::UNKNOWN_PLAYER) ? 1 : 0;
	}

	size_t pgsolve_host_finalize(void* pPackedKernel, void* pPackedParallelProgram) {
		(void)pPackedParallelProgram;
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;

		if (k->pgame_winner == strix_aut::Player::SYS_PLAYER) {
			pfacesTerminal::showInfoMessage(
				std::string("solve_pgame: A controller is found ! [pFaces OpenCL, ") +
				std::to_string(k->pgame_si_iters) + std::string(" SI iters, ") +
				std::to_string(k->pgame_bf_sweeps) + std::string(" BF sweeps]"));
			k->is_realizable = true;
			return 0;
		} else {
			pfacesTerminal::showInfoMessage("solve_pgame: A controller is not found !");
			k->is_realizable = false;
			return 1;
		}
	}

	/* =====================================================================
	 * Kernel initialization, memory setup, and instruction scheduling
	 * ===================================================================== */
	void pFacesOmega::init_solve_pgame() {
		if (!use_gpu_pgame) {
			pParityGameSolver = std::make_shared<PGSISolver<post_func_t, L_x_func_t, L_u_func_t>>(*pParityGame);
			return;
		}

		const size_t n_colors_alloc = std::max<size_t>(1, pgame_n_colors_orig);

		func_infos_solve_pgame = {
			{ fn_ps_zero_u32, {
				std::make_tuple("ps_status", sizeof(cl_uint), 4)
			}},
			{ fn_ps_count_colors, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint), static_cast<size_t>(PS_CFG_LEN)),
				std::make_tuple("sys_succs_color", sizeof(cl_uint), 0),
				std::make_tuple("color_buf",       sizeof(cl_uint), n_colors_alloc)
			}},
			{ fn_ps_remap_colors, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint), 0),
				std::make_tuple("sys_succs_color", sizeof(cl_uint), 0),
				std::make_tuple("color_buf",       sizeof(cl_uint), 0)
			}},
			{ fn_ps_init_state, {
				std::make_tuple("ps_cfg",       sizeof(cl_uint),  0),
				std::make_tuple("sys_winner",   sizeof(cl_char),  0),
				std::make_tuple("env_winner",   sizeof(cl_char),  0),
				std::make_tuple("sys_strategy", sizeof(cl_uchar), 0),
				std::make_tuple("env_strategy", sizeof(cl_uint),  0),
				std::make_tuple("ps_status",    sizeof(cl_uint),  0)
			}},
			{ fn_ps_bf_init_sys, {
				std::make_tuple("ps_cfg",     sizeof(cl_uint),  0),
				std::make_tuple("sys_winner", sizeof(cl_char),  0),
				std::make_tuple("sys_dist",   sizeof(cl_int),   0),
				std::make_tuple("sys_dirty",  sizeof(cl_uchar), 0)
			}},
			{ fn_ps_bf_init_env, {
				std::make_tuple("ps_cfg",     sizeof(cl_uint),  0),
				std::make_tuple("env_winner", sizeof(cl_char),  0),
				std::make_tuple("env_dist",   sizeof(cl_int),   0),
				std::make_tuple("env_dirty",  sizeof(cl_uchar), 0)
			}},
			{ fn_ps_bf_sys_iter, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint),  0),
				std::make_tuple("sys_winner",      sizeof(cl_char),  0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_node",  sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_color", sizeof(cl_uint),  0),
				std::make_tuple("sys_strategy",    sizeof(cl_uchar), 0),
				std::make_tuple("sys_dist",        sizeof(cl_int),   0),
				std::make_tuple("env_dist",        sizeof(cl_int),   0),
				std::make_tuple("sys_dirty",       sizeof(cl_uchar), 0),
				std::make_tuple("env_dirty",       sizeof(cl_uchar), 0),
				std::make_tuple("ps_status",       sizeof(cl_uint),  0)
			}},
			{ fn_ps_bf_env_iter, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint),  0),
				std::make_tuple("env_winner",      sizeof(cl_char),  0),
				std::make_tuple("env_succs_begin", sizeof(cl_uint),  0),
				std::make_tuple("env_succs_node",  sizeof(cl_uint),  0),
				std::make_tuple("env_strategy",    sizeof(cl_uint),  0),
				std::make_tuple("sys_dist",        sizeof(cl_int),   0),
				std::make_tuple("env_dist",        sizeof(cl_int),   0),
				std::make_tuple("sys_dirty",       sizeof(cl_uchar), 0),
				std::make_tuple("env_dirty",       sizeof(cl_uchar), 0),
				std::make_tuple("ps_status",       sizeof(cl_uint),  0)
			}},
			{ fn_ps_si_sys, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint),  0),
				std::make_tuple("sys_winner",      sizeof(cl_char),  0),
				std::make_tuple("env_winner",      sizeof(cl_char),  0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_node",  sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_color", sizeof(cl_uint),  0),
				std::make_tuple("sys_strategy",    sizeof(cl_uchar), 0),
				std::make_tuple("sys_dist",        sizeof(cl_int),   0),
				std::make_tuple("env_dist",        sizeof(cl_int),   0),
				std::make_tuple("ps_status",       sizeof(cl_uint),  0)
			}},
			{ fn_ps_si_env, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint), 0),
				std::make_tuple("sys_winner",      sizeof(cl_char), 0),
				std::make_tuple("env_winner",      sizeof(cl_char), 0),
				std::make_tuple("env_succs_begin", sizeof(cl_uint), 0),
				std::make_tuple("env_succs_node",  sizeof(cl_uint), 0),
				std::make_tuple("env_strategy",    sizeof(cl_uint), 0),
				std::make_tuple("sys_dist",        sizeof(cl_int),  0),
				std::make_tuple("env_dist",        sizeof(cl_int),  0),
				std::make_tuple("ps_status",       sizeof(cl_uint), 0)
			}},
			{ fn_ps_update_env, {
				std::make_tuple("ps_cfg",     sizeof(cl_uint), 0),
				std::make_tuple("env_winner", sizeof(cl_char), 0),
				std::make_tuple("env_dist",   sizeof(cl_int),  0),
				std::make_tuple("ps_status",  sizeof(cl_uint), 0)
			}},
			{ fn_ps_update_sys, {
				std::make_tuple("ps_cfg",          sizeof(cl_uint),  0),
				std::make_tuple("sys_winner",      sizeof(cl_char),  0),
				std::make_tuple("env_winner",      sizeof(cl_char),  0),
				std::make_tuple("sys_succs_begin", sizeof(cl_uint),  0),
				std::make_tuple("sys_succs_node",  sizeof(cl_uint),  0),
				std::make_tuple("sys_strategy",    sizeof(cl_uchar), 0),
				std::make_tuple("sys_dist",        sizeof(cl_int),   0),
				std::make_tuple("env_dist",        sizeof(cl_int),   0)
			}}
		};
	}

	void pFacesOmega::init_mem_solve_pgame() {
		uint32_t* st = reinterpret_cast<uint32_t*>(
			dataPool[getBufferIndex(fn_ps_zero_u32, "ps_status", memReport)].first);
		std::fill_n(st, 4, 0u);

		uint32_t* cfg = reinterpret_cast<uint32_t*>(
			dataPool[getBufferIndex(fn_ps_count_colors, "ps_cfg", memReport)].first);
		std::fill_n(cfg, static_cast<size_t>(PS_CFG_LEN), 0u);
	}

	void pFacesOmega::add_func_solve_pgame(
		std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
		pfacesParallelProgram& parallelProgram
	) {
		const cl::Device& dev = parallelProgram.getTargetDevices()[0];

		auto instrMsg = std::make_shared<pfacesInstruction>();
		instrMsg->setAsMessage("Solving the parity game ... ");
		instrList.push_back(instrMsg);

		if (!use_gpu_pgame) {
			auto syncCpu = std::make_shared<pfacesInstruction>();
			syncCpu->setAsBlockingSyncPoint();
			instrList.push_back(syncCpu);

			auto hostCpu = std::make_shared<pfacesInstruction>();
			hostCpu->setAsHostFunction(solve_pgame_cpu, "solve_pgame_cpu");
			instrList.push_back(hostCpu);
			return;
		}

		// Shared task handles (NDRanges updated dynamically by host callbacks)
		spTaskPsCountColors = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NullRange);
		spTaskPsRemapColors = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NullRange);
		spTaskPsInitState   = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NullRange);
		spTaskPsSysNodes    = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NullRange);
		spTaskPsEnvNodes    = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NullRange);
		auto spTaskOne      = std::make_shared<pfacesDeviceExecuteTask>(cl::NDRange(0, 0, 0), cl::NDRange(1, 1, 1), cl::NDRange(1, 1, 1));

		auto syncStart = std::make_shared<pfacesInstruction>();
		syncStart->setAsBlockingSyncPoint();
		instrList.push_back(syncStart);

		auto instrPrepColors = std::make_shared<pfacesInstruction>();
		instrPrepColors->setAsHostFunction(pgsolve_host_prepare_colors, "pgsolve_prepare_colors");
		instrList.push_back(instrPrepColors);

		auto instrSkipTrivial = std::make_shared<pfacesInstruction>();
		instrSkipTrivial->setAsJumpNe(0); // patched to idxSolveFinalize
		instrList.push_back(instrSkipTrivial);

		// 1. Color reduction on device
		addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "ps_cfg");
		addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "color_buf");
		addExecSharedTask(instrList, dev, *this, fn_ps_count_colors, spTaskPsCountColors);
		addReadBuf(instrList, dev, *this, fn_ps_count_colors, "color_buf");

		auto syncColors = std::make_shared<pfacesInstruction>();
		syncColors->setAsBlockingSyncPoint();
		instrList.push_back(syncColors);

		auto instrAfterColors = std::make_shared<pfacesInstruction>();
		instrAfterColors->setAsHostFunction(pgsolve_host_after_colors, "pgsolve_after_colors");
		instrList.push_back(instrAfterColors);

		// Create & bind exact-sized solver device buffers via pFaces VM
		addUpdateArg(instrList, *this, fn_ps_init_state,  "sys_winner");
		addUpdateArg(instrList, *this, fn_ps_init_state,  "env_winner");
		addUpdateArg(instrList, *this, fn_ps_init_state,  "sys_strategy");
		addUpdateArg(instrList, *this, fn_ps_init_state,  "env_strategy");
		addUpdateArg(instrList, *this, fn_ps_bf_init_sys, "sys_dist");
		addUpdateArg(instrList, *this, fn_ps_bf_init_sys, "sys_dirty");
		addUpdateArg(instrList, *this, fn_ps_bf_init_env, "env_dist");
		addUpdateArg(instrList, *this, fn_ps_bf_init_env, "env_dirty");

		addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "ps_cfg");
		addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "color_buf");
		addExecSharedTask(instrList, dev, *this, fn_ps_remap_colors, spTaskPsRemapColors);
		addExecSharedTask(instrList, dev, *this, fn_ps_init_state,   spTaskPsInitState);

		// Helper: emit full adaptively-batched Strategy Iteration + Bellman-Ford VM loop for a player
		auto emitPlayerSiLoop = [&](bool isSys) {
			auto& spBatchJump = isSys ? spInstrBfBatchJumpSys : spInstrBfBatchJumpEnv;
			auto& sweepEntries = isSys ? bfSweepEntryIdxSys : bfSweepEntryIdxEnv;
			sweepEntries.clear();
			sweepEntries.reserve(PG_BF_MAX_UNROLL);

			auto enqueueBfSweep = [&](bool trackChange) {
				if (isSys) {
					addExecSharedTask(instrList, dev, *this, fn_ps_bf_sys_iter, spTaskPsSysNodes);
					if (trackChange) {
						addExecSharedTask(instrList, dev, *this, fn_ps_zero_u32, spTaskOne);
					}
					addExecSharedTask(instrList, dev, *this, fn_ps_bf_env_iter, spTaskPsEnvNodes);
				} else {
					addExecSharedTask(instrList, dev, *this, fn_ps_bf_env_iter, spTaskPsEnvNodes);
					if (trackChange) {
						addExecSharedTask(instrList, dev, *this, fn_ps_zero_u32, spTaskOne);
					}
					addExecSharedTask(instrList, dev, *this, fn_ps_bf_sys_iter, spTaskPsSysNodes);
				}
			};

			auto syncBeforeSi = std::make_shared<pfacesInstruction>();
			syncBeforeSi->setAsBlockingSyncPoint();
			instrList.push_back(syncBeforeSi);

			const size_t idxSiLoop = instrList.size();
			auto instrSiBegin = std::make_shared<pfacesInstruction>();
			instrSiBegin->setAsHostFunction(
				isSys ? pgsolve_host_si_begin_sys : pgsolve_host_si_begin_env,
				isSys ? "pgsolve_si_begin_sys" : "pgsolve_si_begin_env");
			instrList.push_back(instrSiBegin);

			addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "ps_cfg");
			addExecSharedTask(instrList, dev, *this, fn_ps_bf_init_sys, spTaskPsSysNodes);
			addExecSharedTask(instrList, dev, *this, fn_ps_bf_init_env, spTaskPsEnvNodes);

			// Sweep 0 (force_all = 1)
			enqueueBfSweep(true);
			addReadBuf(instrList, dev, *this, fn_ps_zero_u32, "ps_status");

			auto syncSweep0 = std::make_shared<pfacesInstruction>();
			syncSweep0->setAsBlockingSyncPoint();
			instrList.push_back(syncSweep0);

			auto instrAfterSweep0 = std::make_shared<pfacesInstruction>();
			instrAfterSweep0->setAsHostFunction(
				isSys ? pgsolve_host_bf_after_sweep0_sys : pgsolve_host_bf_after_sweep0_env,
				isSys ? "pgsolve_bf_after_sweep0_sys" : "pgsolve_bf_after_sweep0_env");
			instrList.push_back(instrAfterSweep0);

			auto instrSkipBatchLoop = std::make_shared<pfacesInstruction>();
			instrSkipBatchLoop->setAsJumpNe(0); // patched to idxAfterBfLoop
			instrList.push_back(instrSkipBatchLoop);

			// Switch ps_cfg.force_all to 0 once before batched sweeps
			addWriteBuf(instrList, dev, *this, fn_ps_count_colors, "ps_cfg");

			// Batched Bellman-Ford fixpoint ladder (adaptive 2 -> 4 -> 8 -> 16 sweeps per sync!)
			const size_t idxBfBatchEntry = instrList.size();
			spBatchJump = std::make_shared<pfacesInstruction>();
			spBatchJump->setAsJumpUnconditional(idxBfBatchEntry + 1);
			instrList.push_back(spBatchJump);

			for (size_t s = 0; s < PG_BF_MAX_UNROLL; ++s) {
				sweepEntries.push_back(instrList.size());
				enqueueBfSweep(s + 1 == PG_BF_MAX_UNROLL);
			}

			addReadBuf(instrList, dev, *this, fn_ps_zero_u32, "ps_status");

			auto syncBatch = std::make_shared<pfacesInstruction>();
			syncBatch->setAsBlockingSyncPoint();
			instrList.push_back(syncBatch);

			auto instrCheckBatch = std::make_shared<pfacesInstruction>();
			instrCheckBatch->setAsHostFunction(
				isSys ? pgsolve_host_bf_check_batch_sys : pgsolve_host_bf_check_batch_env,
				isSys ? "pgsolve_bf_check_batch_sys" : "pgsolve_bf_check_batch_env");
			instrList.push_back(instrCheckBatch);

			auto instrBatchBack = std::make_shared<pfacesInstruction>();
			instrBatchBack->setAsJumpNe(idxBfBatchEntry);
			instrList.push_back(instrBatchBack);

			// Strategy Improvement + Winner Update (single GPU burst + 16-byte status readback)
			const size_t idxAfterBfLoop = instrList.size();
			instrSkipBatchLoop->setAsJumpNe(idxAfterBfLoop);

			addExecSharedTask(instrList, dev, *this, fn_ps_zero_u32, spTaskOne);
			addExecSharedTask(instrList, dev, *this, isSys ? fn_ps_si_sys : fn_ps_si_env, isSys ? spTaskPsSysNodes : spTaskPsEnvNodes);
			addExecSharedTask(instrList, dev, *this, fn_ps_update_env, spTaskPsEnvNodes);
			addExecSharedTask(instrList, dev, *this, fn_ps_update_sys, spTaskPsSysNodes);
			addReadBuf(instrList, dev, *this, fn_ps_zero_u32, "ps_status");

			auto syncSi = std::make_shared<pfacesInstruction>();
			syncSi->setAsBlockingSyncPoint();
			instrList.push_back(syncSi);

			auto instrCheckSi = std::make_shared<pfacesInstruction>();
			instrCheckSi->setAsHostFunction(pgsolve_host_si_check_continue, "pgsolve_si_check_continue");
			instrList.push_back(instrCheckSi);

			auto instrSiBack = std::make_shared<pfacesInstruction>();
			instrSiBack->setAsJumpNe(idxSiLoop);
			instrList.push_back(instrSiBack);
		};

		// 2. Strategy iteration for SYS_PLAYER
		emitPlayerSiLoop(true);

		// Skip ENV_PLAYER if SYS_PLAYER already decided initial state winner
		auto instrCheckSkipEnv = std::make_shared<pfacesInstruction>();
		instrCheckSkipEnv->setAsHostFunction(pgsolve_host_check_skip_env, "pgsolve_check_skip_env");
		instrList.push_back(instrCheckSkipEnv);

		auto instrSkipEnv = std::make_shared<pfacesInstruction>();
		instrSkipEnv->setAsJumpNe(0); // patched to idxSolveFinalize
		instrList.push_back(instrSkipEnv);

		// 3. Strategy iteration for ENV_PLAYER
		emitPlayerSiLoop(false);

		// 4. Finalize & return 0 (realizable) or 1 (unrealizable) for func_implement
		const size_t idxSolveFinalize = instrList.size();
		instrSkipTrivial->setAsJumpNe(idxSolveFinalize);
		instrSkipEnv->setAsJumpNe(idxSolveFinalize);

		auto syncFin = std::make_shared<pfacesInstruction>();
		syncFin->setAsBlockingSyncPoint();
		instrList.push_back(syncFin);

		auto instrFinalize = std::make_shared<pfacesInstruction>();
		instrFinalize->setAsHostFunction(pgsolve_host_finalize, "pgsolve_finalize");
		instrList.push_back(instrFinalize);
	}
}
