/*
 * func_implement.cpp
 *
 *  Created on: 16.09.2020
 *      Author: M. Khaled
 *  Refactored: Reads compact CSR + strategy buffers via pFaces VM instructions
 *              and extracts the Mealy machine directly from parallelProgram.m_dataPool.
 */

#include "omega.h"
#include <deque>
#include <limits>
#include <map>

namespace pFacesOmegaKernels {

	// gen controller ?
	bool gen_controller = false;

	namespace {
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

		machine_t extractMealyFromPool(pFacesOmega& k, const pfacesParallelProgram& prog) {
			const state_id_t TOP_STATE  = std::numeric_limits<state_id_t>::max();
			const symbolic_t ANY_INPUT  = std::numeric_limits<symbolic_t>::max();
			const symbolic_t ANY_OUTPUT = std::numeric_limits<symbolic_t>::max();

			machine_t machine;
			if (k.pgame_trivial_top) {
				machine.push_back({ MachineTransition(0, ANY_INPUT, {ANY_OUTPUT}) });
				return machine;
			}

			const uint32_t* env_succs_begin = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_scan_l0",      "env_succs_begin", k.memReport)].first);
			const uint32_t* env_succs_node  = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_fill_env_csr", "env_succs_node",  k.memReport)].first);
			const uint32_t* env_input_x     = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_fill_env_csr", "env_input_x",     k.memReport)].first);

			const uint32_t* sys_succs_begin = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_scan_l0",      "sys_succs_begin", k.memReport)].first);
			const uint32_t* sys_succs_node  = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_fill_sys_csr", "sys_succs_node",  k.memReport)].first);
			const uint32_t* sys_output_u    = reinterpret_cast<const uint32_t*>(
				prog.m_dataPool[k.getBufferIndex("pgame_fill_sys_csr", "sys_output_u",    k.memReport)].first);
			const uint8_t*  sys_strategy    = reinterpret_cast<const uint8_t*>(
				prog.m_dataPool[k.getBufferIndex("pgsolve_init_state", "sys_strategy",    k.memReport)].first);

			std::vector<strix_aut::node_id_t> state_map(k.pgame_n_env_nodes, strix_aut::NODE_NONE);
			std::deque<uint32_t> q_bfs;
			q_bfs.push_back(0u);
			machine.push_back({});
			state_map[0u] = 0u;

			while (!q_bfs.empty()) {
				const uint32_t env_node = q_bfs.front();
				q_bfs.pop_front();
				const state_id_t state = state_map[env_node];

				std::map<MachineSuccessor, std::vector<symbolic_t>> input_list;

				const uint32_t eb = env_succs_begin[env_node];
				const uint32_t ee = env_succs_begin[env_node + 1u];
				for (uint32_t env_edge = eb; env_edge < ee; ++env_edge) {
					const uint32_t sys_node = env_succs_node[env_edge];
					std::map<uint32_t, std::vector<symbolic_t>> successor_list;

					const uint32_t sb = sys_succs_begin[sys_node];
					const uint32_t se = sys_succs_begin[sys_node + 1u];
					for (uint32_t sys_edge = sb; sys_edge < se; ++sys_edge) {
						if (sys_strategy[sys_edge] != 0u) {
							const uint32_t succ = sys_succs_node[sys_edge];
							const symbolic_t u_out = static_cast<symbolic_t>(sys_output_u[sys_edge]);
							successor_list[succ].push_back(u_out);
						}
					}

					if (successor_list.empty()) {
						throw std::runtime_error("implement: winning env_node reached sys_node with 0 winning edges.");
					}

					// Heuristic: prefer TOP, else already-explored successor, else max non-determinism
					auto succ_it = successor_list.begin();
					bool succ_explored = false;
					size_t succ_num_outputs = 0;

					for (auto it = successor_list.begin(); it != successor_list.end(); ++it) {
						const uint32_t cur_succ = it->first;
						if (cur_succ == strix_aut::NODE_TOP) {
							succ_it = it;
							break;
						}
						const bool cur_explored = (state_map[cur_succ] != strix_aut::NODE_NONE);
						const size_t cur_n_out  = it->second.size();
						if ((cur_explored && !succ_explored) ||
							(cur_explored == succ_explored && cur_n_out > succ_num_outputs)) {
							succ_it = it;
							succ_num_outputs = cur_n_out;
							succ_explored = cur_explored;
						}
					}

					const uint32_t chosen_succ = succ_it->first;
					state_id_t mealy_succ;
					if (chosen_succ == strix_aut::NODE_TOP) {
						mealy_succ = TOP_STATE;
					} else {
						if (state_map[chosen_succ] == strix_aut::NODE_NONE) {
							const state_id_t new_state = static_cast<state_id_t>(machine.size());
							machine.push_back({});
							state_map[chosen_succ] = new_state;
							q_bfs.push_back(chosen_succ);
						}
						mealy_succ = state_map[chosen_succ];
					}

					const std::vector<symbolic_t>& sys_outputs = succ_it->second;
					if (mealy_succ != TOP_STATE || sys_outputs[0] != ANY_OUTPUT) {
						const symbolic_t x_in = static_cast<symbolic_t>(env_input_x[env_edge]);
						MachineSuccessor key(mealy_succ, sys_outputs);
						input_list[key].push_back(x_in);
					}
				}

				for (const auto& entry : input_list) {
					for (symbolic_t inp : entry.second) {
						machine[state].push_back(MachineTransition(entry.first.successor, inp, entry.first.output));
					}
				}
			}

			bool has_top_state = false;
			const state_id_t top_state = static_cast<state_id_t>(machine.size());
			for (state_id_t s = 0; s < machine.size(); ++s) {
				for (auto& t : machine[s]) {
					if (t.nextState == TOP_STATE) {
						has_top_state = true;
						t.nextState = top_state;
					}
				}
			}
			if (has_top_state) {
				machine.push_back({ MachineTransition(top_state, ANY_INPUT, {ANY_OUTPUT}) });
			}

			return machine;
		}
	}

	/* to init the function */
	void pFacesOmega::init_implement() {

		gen_controller = m_spCfg->readConfigValueBool("implementation.generate_controller");

		if (!gen_controller)
			return;

		std::string str_impl_type = m_spCfg->readConfigValueString("implementation.type");
		MachineSemantic impl_type;
		if (str_impl_type == std::string("mealy_machine"))
			impl_type = MachineSemantic::MEALY;
		else if (str_impl_type == std::string("moore_machine"))
			impl_type = MachineSemantic::MOORE;
		else
			throw std::runtime_error("Invalid implementation type in config file");

		// initiate a machine to contain the implementation
		pControllerImpl = std::make_shared<Machine<post_func_t, L_x_func_t, L_u_func_t>>(impl_type);
	}

	size_t implement_check_skip_readback(void* pPackedKernel, void* pPackedParallelProgram) {
		(void)pPackedParallelProgram;
		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		return k->pgame_trivial_top ? 1 : 0;
	}

	size_t implement(void* pPackedKernel, void* pPackedParallelProgram) {

		pFacesOmega* k = (pFacesOmega*)pPackedKernel;
		pfacesParallelProgram* prog = (pfacesParallelProgram*)pPackedParallelProgram;

		if (k->use_gpu_pgame) {
			k->pControllerImpl->setMachine(extractMealyFromPool(*k, *prog));
		} else {
			k->pControllerImpl->construct(*k->pParityGame, *k->pParityGameSolver);
		}

		std::string config_dir = pfacesFileIO::getFileDirectoryPath(prog->m_spCfgReader->getConfigFilePath());
		std::string target_file = config_dir + prog->m_spCfgReader->readConfigValueString("project_name") + std::string(".mdf");

		k->pControllerImpl->writeToFile(target_file);

		// gen code ?
		bool gen_code = prog->m_spCfgReader->readConfigValueBool("implementation.generate_code");
		if (gen_code) {
			std::string module_name = prog->m_spCfgReader->readConfigValueString("implementation.module_name");
			CodeTypes code_type = MachineCodeGenerator::parse_code_type(prog->m_spCfgReader->readConfigValueString("implementation.code_type"));
			MachineCodeGenerator codeGenerator(k->kernel_path, module_name, config_dir);
			codeGenerator.machine2code(k->pControllerImpl->getTransitions(), code_type);
		}

		return 0;
	}

	/* add the function to the instruction list */
	void pFacesOmega::add_func_implement(
		std::vector<std::shared_ptr<pfacesInstruction>>& instrList,
		pfacesParallelProgram& parallelProgram
	) {
		if (!gen_controller)
			return;

		const cl::Device& dev = parallelProgram.getTargetDevices()[0];

		/* skip controller generation if no controller was found */
		auto instr_jumpSkipGenController = std::make_shared<pfacesInstruction>();
		instr_jumpSkipGenController->setAsJumpNe(0); // patched to idxFailedMsg
		instrList.push_back(instr_jumpSkipGenController);

		auto instrMsg_start_implement = std::make_shared<pfacesInstruction>();
		instrMsg_start_implement->setAsMessage("Generating the controller implementation ... ");
		instrList.push_back(instrMsg_start_implement);

		auto syncBeforeImpl = std::make_shared<pfacesInstruction>();
		syncBeforeImpl->setAsBlockingSyncPoint();
		instrList.push_back(syncBeforeImpl);

		if (use_gpu_pgame) {
			auto instrCheckSkipRead = std::make_shared<pfacesInstruction>();
			instrCheckSkipRead->setAsHostFunction(implement_check_skip_readback, "implement_check_skip_readback");
			instrList.push_back(instrCheckSkipRead);

			auto instrSkipRead = std::make_shared<pfacesInstruction>();
			instrSkipRead->setAsJumpNe(0); // patched to idxHostImplement
			instrList.push_back(instrSkipRead);

			// Read compact CSR + winning strategy buffers back via pFaces VM
			addReadBuf(instrList, dev, *this, "pgame_scan_l0",      "env_succs_begin");
			addReadBuf(instrList, dev, *this, "pgame_fill_env_csr", "env_succs_node");
			addReadBuf(instrList, dev, *this, "pgame_fill_env_csr", "env_input_x");
			addReadBuf(instrList, dev, *this, "pgame_scan_l0",      "sys_succs_begin");
			addReadBuf(instrList, dev, *this, "pgame_fill_sys_csr", "sys_succs_node");
			addReadBuf(instrList, dev, *this, "pgame_fill_sys_csr", "sys_output_u");
			addReadBuf(instrList, dev, *this, "pgsolve_init_state", "sys_strategy");

			auto syncAfterRead = std::make_shared<pfacesInstruction>();
			syncAfterRead->setAsBlockingSyncPoint();
			instrList.push_back(syncAfterRead);

			instrSkipRead->setAsJumpNe(instrList.size());
		}

		auto instr_hostImplement = std::make_shared<pfacesInstruction>();
		instr_hostImplement->setAsHostFunction(implement, "implement");
		instrList.push_back(instr_hostImplement);

		auto instr_jumpSkipFailMsg = std::make_shared<pfacesInstruction>();
		instr_jumpSkipFailMsg->setAsJumpUnconditional(instrList.size() + 2);
		instrList.push_back(instr_jumpSkipFailMsg);

		instr_jumpSkipGenController->setAsJumpNe(instrList.size());

		auto instrMsg_failed = std::make_shared<pfacesInstruction>();
		instrMsg_failed->setAsMessage("A controller could not be found !");
		instrList.push_back(instrMsg_failed);
	}
}
