/*
 * omega.h
 *
 *  Created on: 27.08.2020
 *      Author: M. Khaled
 */
#pragma once
#include <pfaces-sdk.h>
#include "omegaControlProblem.h"
#include "omegaParityGames.h"
#include "omegaImplementation.h"
#include "omegaUtils.h"

#include <cstdint>

// comment this to exclude the test functions
//#define TEST_FUNCTION

namespace pFacesOmegaKernels {

	// special types
	typedef std::tuple<std::string, size_t, size_t> arg_info;
	typedef std::pair<std::string, std::vector<arg_info>> func_info;

	// Indices into pg_cfg[24] (must match omega_pgame_construct.cl)
	enum PgCfgSlot : size_t {
		PG_CFG_N_X = 0,
		PG_CFG_N_X_EXT = 1,
		PG_CFG_N_U = 2,
		PG_CFG_N_INIT = 3,
		PG_CFG_Q0 = 4,
		PG_CFG_HAS_X_APS = 5,
		PG_CFG_HAS_U_APS = 6,
		PG_CFG_N_STATE_APS = 7,
		PG_CFG_N_LETTERS = 8,
		PG_CFG_N_QX_LO = 9,
		PG_CFG_N_QX_HI = 10,
		PG_CFG_N_QXU_LO = 11,
		PG_CFG_N_QXU_HI = 12,
		PG_CFG_FRONT_SZ = 13,
		PG_CFG_FRONT_TOGGLE = 14,
		PG_CFG_N_SYS = 15,
		PG_CFG_N_ENV = 16,
		PG_CFG_SYS_NB1 = 17,
		PG_CFG_SYS_NB2 = 18,
		PG_CFG_ENV_NB1 = 19,
		PG_CFG_ENV_NB2 = 20,
		PG_CFG_LEN = 24
	};

	// Indices into ps_cfg[16] (must match omega_pgame_solve.cl)
	enum PsCfgSlot : size_t {
		PS_CFG_N_SYS = 0,
		PS_CFG_N_ENV = 1,
		PS_CFG_N_SYS_EDGES = 2,
		PS_CFG_N_COLORS = 3,
		PS_CFG_PARITY = 4,
		PS_CFG_PLAYER = 5,
		PS_CFG_FORCE_ALL = 6,
		PS_CFG_LEN = 16
	};

	static constexpr size_t PG_SCAN_WG_DEFAULT = 256;
	static constexpr size_t PG_BF_MAX_UNROLL = 16;

	// externs for global vars
	extern const std::string discover_x_aps_func_name;
	extern const std::vector<std::string> discover_x_aps_arg_names;
	extern const std::string discover_u_aps_func_name;
	extern const std::vector<std::string> discover_u_aps_arg_names;
	extern const std::string construct_symmodel_func_name;
	extern const std::vector<std::string> construct_symmodel_arg_names;

	// class: pFacesOmega, a 2d-kernel
	class pFacesOmega : public pfaces2DKernel {
	public:
		// the config management object
		const std::shared_ptr<pfacesConfigurationReader> m_spCfg;

		// the memory info
		std::vector<std::pair<char*, size_t>> dataPool;
		pFacesMemoryAllocationReport memReport;

		// pointers to spec/sym_model/game wrappers
		std::shared_ptr<SymSpec<L_x_func_t, L_u_func_t>> pSymSpec;
		std::shared_ptr<SymModel<post_func_t>> pSymModel;
		std::shared_ptr<PGame<post_func_t, L_x_func_t, L_u_func_t>> pParityGame;
		std::shared_ptr<PGSISolver<post_func_t, L_x_func_t, L_u_func_t>> pParityGameSolver;
		std::shared_ptr<Machine<post_func_t, L_x_func_t, L_u_func_t>> pControllerImpl;
		bool use_gpu_pgame = true;

		// some vars
		std::string kernel_path;
		std::vector<std::string> param_names;
		std::vector<std::string> param_values;
		std::string extra_inc_dir;
		size_t verbosity;
		size_t x_dim;
		size_t u_dim;
		std::vector<concrete_t> x_lb, x_ub, x_qs;
		std::vector<concrete_t> u_lb, u_ub, u_qs;
		std::vector<symbolic_t> x_widths;
		std::vector<symbolic_t> u_widths;
		size_t x_symbols;
		size_t u_symbols;
		size_t xu_symbols;
		bool is_realizable = false;

		// some ranges/offsets
		cl::NDRange ndKernelRange_X;
		cl::NDRange ndKernelRange_U;
		cl::NDRange ndKernelRange_XU;
		cl::NDRange ndKernelOffset;

		// general private functions
		void init_kernel();
		void init_kernel_functions();
		void create_instructions(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);
		void init_memory();

		// helper to dynamically resize a pFaces dataPool entry (paired with UPDATE_KERNEL_FUNC_ARG)
		void resizePoolBuffer(pfacesParallelProgram& prog, size_t bufIdx, size_t byteSize);

		// vars/funcs for: discover_x_aps (func_discover_x_aps.cpp)
		size_t x_aps_count;
		size_t size_struct_x_ap_subset;
		bool dont_discover_x_aps = false;
		func_info func_info_discover_x_aps;
		std::vector<std::string> x_aps;
		std::vector<hyperrect> x_aps_subsets;
		std::vector<char> x_aps_subsets_map;
		void write_ss_ap_subset(char* pData, const std::vector<concrete_t> lb, const std::vector<concrete_t> ub);
		void init_discover_x_aps();
		void add_func_discover_x_aps(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);
		void init_mem_discover_x_aps();

		// vars/funcs for: discover_u_aps (func_discover_u_aps.cpp)
		size_t u_aps_count;
		size_t size_struct_u_ap_subset;
		bool dont_discover_u_aps = false;
		func_info func_info_discover_u_aps;
		std::vector<std::string> u_aps;
		std::vector<hyperrect> u_aps_subsets;
		std::vector<char> u_aps_subsets_map;
		void write_is_ap_subset(char* pData, const std::vector<concrete_t> lb, const std::vector<concrete_t> ub);
		void init_discover_u_aps();
		void add_func_discover_u_aps(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);
		void init_mem_discover_u_aps();

		// vars/funcs for: construct_symmodel (func_construct_symmodel.cpp)
		size_t size_struct_xu_posts;
		std::vector<symbolic_t> initial_states;
		func_info func_info_construct_symmodel;
		void init_construct_symmodel();
		void add_func_construct_symmodel(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);
		void init_mem_construct_symmodel();

		// vars/funcs for: construct_pgame (func_construct_pgame.cpp)
		std::vector<func_info> func_infos_construct_pgame;
		std::vector<uint32_t> pgame_unique_init;
		size_t pgame_scan_wg = PG_SCAN_WG_DEFAULT;
		uint32_t pgame_n_q = 0;
		uint32_t pgame_n_letters = 0;
		uint32_t pgame_n_colors_orig = 1;
		uint32_t pgame_n_colors_reduced = 1;
		int32_t pgame_parity = 0;
		bool pgame_trivial_top = false;
		bool pgame_trivial_bottom = false;
		uint32_t pgame_n_sys_nodes = 0;
		uint32_t pgame_n_env_nodes = 0;
		uint32_t pgame_n_sys_edges = 0;
		uint32_t pgame_n_env_edges = 0;
		uint32_t pgame_bfs_levels = 0;
		uint32_t pgame_front_toggle = 0;

		// Dynamic NDRange task handles for construct_pgame
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgInitMaps;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgInitRoot;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgBfsSys;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgBfsEnv;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgCountSysDeg;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgScanL0;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgScanL1;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgScanL2;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgScanAdd;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgFillSysCsr;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPgFillEnvCsr;

		void init_construct_pgame();
		void init_mem_construct_pgame();
		void add_func_construct_pgame(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);

		// vars/funcs for: solve_pgame (func_solve_pgame.cpp)
		std::vector<func_info> func_infos_solve_pgame;
		strix_aut::Player pgame_winner = strix_aut::Player::UNKNOWN_PLAYER;
		uint32_t pgame_si_iters = 0;
		uint32_t pgame_bf_sweeps = 0;
		uint32_t pgame_cur_batch = 2;
		uint32_t pgame_max_batch = 16;

		// Dynamic NDRange task handles & batch jump handles for solve_pgame
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPsCountColors;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPsRemapColors;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPsInitState;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPsSysNodes;
		std::shared_ptr<pfacesDeviceExecuteTask> spTaskPsEnvNodes;
		std::shared_ptr<pfacesInstruction> spInstrBfBatchJumpSys;
		std::shared_ptr<pfacesInstruction> spInstrBfBatchJumpEnv;
		std::vector<size_t> bfSweepEntryIdxSys;
		std::vector<size_t> bfSweepEntryIdxEnv;

		void init_solve_pgame();
		void init_mem_solve_pgame();
		void add_func_solve_pgame(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);

		// vars/funcs for: implement (func_implement.cpp)
		void init_implement();
		void add_func_implement(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram);

		pFacesOmega(
			const std::shared_ptr<pfacesKernelLaunchState>& spLaunchState,
			const std::shared_ptr<pfacesConfigurationReader>& spCfg
		);
		~pFacesOmega() = default;

		void configureParallelProgram(pfacesParallelProgram& parallelProgram);
		void configureTuneParallelProgram(pfacesParallelProgram& tuneParallelProgram, size_t targetFunctionIdx);
	};

	/* a pointer to the only object */
	extern pFacesOmega* pKernel;
}
