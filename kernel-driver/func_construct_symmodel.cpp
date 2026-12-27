/*
 * func_construct_symmodel.cpp
 *
 *  Created on: 10.09.2020
 *      Author: M. Khaled
 */

#include "omega.h"

namespace pFacesOmegaKernels {
    
	/* constants to represent the function name and the names of its arguments */
    const concrete_t inf_val = std::numeric_limits<concrete_t>::infinity();
	const std::string construct_symmodel_func_name = std::string("construct_symmodel");
	const std::vector<std::string> construct_symmodel_arg_names = {
		"xu_posts_bags"
	};

#ifdef TEST_FUNCTION
	/* a host-side function to retrieve the memory ant test the output */
	size_t test_construct_symmodel(void* pPackedKernel, void* pPackedParallelProgram){
		static pfacesParallelProgram*  pParallelProgram = (pfacesParallelProgram*)pPackedParallelProgram;
		static pFacesOmega* pKernel = (pFacesOmega*)pPackedKernel;

        size_t buff0Idx = pKernel->getBufferIndex(construct_symmodel_func_name, construct_symmodel_arg_names[0], pKernel->memReport);
		static concrete_t* pData	= (concrete_t*)pParallelProgram->m_dataPool[buff0Idx].first;

        size_t num_cons_in_struct = pKernel->size_struct_xu_posts / sizeof(concrete_t);
        size_t num_xu_concs = pKernel->xu_symbols * num_cons_in_struct;
		for (size_t i=0; i<num_xu_concs; i++){
			if(pData[i] == inf_val){
                throw std::runtime_error(
                    std::string("test_construct_symmodel: XU element ") +
                    std::to_string((size_t)(i/num_cons_in_struct)) +
                    std::string(" has element in struct xu_posts left unwritten.")
                );
            }
		}
        
        pfacesTerminal::showInfoMessage(
            std::string("Symbolic model construction test completed successfully!")
        );
		return 0;
	}
#endif

	/* a host-side funcion to dump the symbolic model (fast buffered I/O) */
	size_t write_symmodel(void* pPackedKernel, void* pPackedParallelProgram){
		pfacesParallelProgram* pParallelProgram = (pfacesParallelProgram*)pPackedParallelProgram;
		pFacesOmega* pKernel = (pFacesOmega*)pPackedKernel;

		size_t buff0Idx = pKernel->getBufferIndex(construct_symmodel_func_name, construct_symmodel_arg_names[0], pKernel->memReport);
		concrete_t* pData = (concrete_t*)pParallelProgram->m_dataPool[buff0Idx].first;

		std::string target_file =
			pfacesFileIO::getFileDirectoryPath(pParallelProgram->m_spCfgReader->getConfigFilePath()) +
			pParallelProgram->m_spCfgReader->readConfigValueString("project_name") +
			std::string(".symmodel");

		FILE* fp = std::fopen(target_file.c_str(), "wb");
		if (!fp) {
			throw std::runtime_error("write_symmodel: failed to open output file: " + target_file);
		}
		std::vector<char> io_buf(1 << 20); // 1 MiB write buffer
		std::setvbuf(fp, io_buf.data(), _IOFBF, io_buf.size());

		const size_t num_cons_in_struct = pKernel->size_struct_xu_posts / sizeof(concrete_t);
		const size_t x_dim = pKernel->x_dim;
		const size_t u_symbols = pKernel->u_symbols;
		char line_buf[512];
		for (size_t x_flat = 0; x_flat < pKernel->x_symbols; x_flat++){
			for (size_t u_flat = 0; u_flat < u_symbols; u_flat++){
				size_t xu_flat = u_flat + x_flat * u_symbols;
				int pos = std::snprintf(line_buf, sizeof(line_buf), "[x_%zu,u_%zu] => ", x_flat, u_flat);
				for (size_t i = 0; i < x_dim; i++){
					double post_i_lb = static_cast<double>(pData[xu_flat * num_cons_in_struct + i]);
					double post_i_ub = static_cast<double>(pData[xu_flat * num_cons_in_struct + i + x_dim]);
					pos += std::snprintf(
						line_buf + pos, sizeof(line_buf) - static_cast<size_t>(pos),
						i < (x_dim - 1) ? "[%g,%g]x" : "[%g,%g]\n",
						post_i_lb, post_i_ub);
				}
				std::fwrite(line_buf, 1, static_cast<size_t>(pos), fp);
			}
		}
		std::fclose(fp);
		return 0;
	}
	
	/* to init the function */
	void pFacesOmega::init_construct_symmodel(){

		// size of the xu_posts struct in bytes
		size_struct_xu_posts = 2 * x_dim * sizeof(concrete_t);

		// get the initial state
		auto initial_hrs = OmegaUtils::extractHyperrects(m_spCfg->readConfigValueString("system.states.initial_set"), x_dim);
		if(initial_hrs.size() != 1)
			throw std::runtime_error("pFacesOmega::init_construct_symmodel: initial_set should have exactly one hyper-rectangle.");
		initial_states = OmegaUtils::GetSymbolsInHyperrect(initial_hrs[0], x_qs, x_lb, x_widths);
		
#ifdef TEST_FUNCTION		
		std::string initial_states_info = "";
		initial_states_info += std::string("Initial set has ") + std::to_string(initial_states.size())  + std::string(" elemnts.");
		/*
		for (symbolic_t x : initial_states)
			initial_states_info += std::string(" x_") + std::to_string(x);
		*/
		pfacesTerminal::showInfoMessage(
            std::string("Symbolic model: " + initial_states_info)
        );
#endif

		// fill the func info
    	func_info_construct_symmodel = 
        	std::make_pair<std::string, std::vector<arg_info>>(
				construct_symmodel_func_name.c_str(), {
					std::make_tuple(construct_symmodel_arg_names[0], size_struct_xu_posts, xu_symbols)
				});

		/* init any required params */
		param_values.push_back(m_spCfg->readConfigValueString("system.dynamics.step_time"));
		param_names.push_back("@@STEP_TIME@@");    
	}

	/* add the function to the instruction list */
    void pFacesOmega::add_func_construct_symmodel(std::vector<std::shared_ptr<pfacesInstruction>>& instrList, pfacesParallelProgram& parallelProgram){

		const cl::Device& targetDevice = parallelProgram.getTargetDevices()[0];
		const bool multiDev = parallelProgram.countTargetDevices() > 1;

		// index of the function and number of its arguments in the kernel
		size_t funcIdx = getKernelFunctionIndex(func_info_construct_symmodel.first);
		size_t numArgs = func_info_construct_symmodel.second.size();

		/* a message to declare start of execution */
		std::shared_ptr<pfacesInstruction> instrMsg_start_construct_symmodel = std::make_shared<pfacesInstruction>();
		instrMsg_start_construct_symmodel->setAsMessage("Constructing the symbolic model in parallel ... ");
		instrList.push_back(instrMsg_start_construct_symmodel);	

		/* distribute across target devices using pfacesParallelAdvisor */
		pfacesParallelAdvisor advisor(parallelProgram.getMachine(), parallelProgram.getTargetDevicesIndicies());
		cl::NDRange rangeXU = ndKernelRange_XU;
		cl::NDRange offsetXU = ndKernelOffset;
		auto perDevJobs = advisor.distributeJob(
			*this, funcIdx, rangeXU, offsetXU,
			parallelProgram.m_isFixedJobDistribution, parallelProgram.m_fixedJobDistribution,
			true, false, false);

		const size_t bytesPerXRow = u_symbols * size_struct_xu_posts;
		for (auto& job : perDevJobs) {
			if (multiDev) {
				const size_t xOff = job->getTasks()[0]->ndRangeOffset[0];
				const size_t xCnt = job->getTasks()[0]->ndRangeGlobal[0];
				job->setSubBufferBase(0, xOff * bytesPerXRow);
				job->setSubBufferSize(0, xCnt * bytesPerXRow);
			}
			auto devFunctionInstruction = std::make_shared<pfacesInstruction>();
			devFunctionInstruction->setAsDeviceExecute(job);
			instrList.push_back(devFunctionInstruction);
		}

		if (multiDev) {
			auto syncExec = std::make_shared<pfacesInstruction>();
			syncExec->setAsBlockingSyncPoint();
			instrList.push_back(syncExec);
		}

		/* dump symbolic model ? */
		bool write_symmoodel = m_spCfg->readConfigValueBool("system.write_symmodel");

		/* read the result memory buffer only when host needs it (keeps xu_posts_bags resident on device!) */
		bool needHostRead = (!use_gpu_pgame || multiDev || write_symmoodel);
#ifdef TEST_FUNCTION
		needHostRead = true;
#endif
		if (needHostRead) {
			std::shared_ptr<pfacesInstruction> instr_readArg0 = std::make_shared<pfacesInstruction>();
			instr_readArg0->setAsReadDeviceBuffer(
				std::make_shared<pfacesDeviceReadJob>(targetDevice, funcIdx, numArgs, 0));
			instrList.push_back(instr_readArg0);
			if (multiDev) {
				auto syncRead = std::make_shared<pfacesInstruction>();
				syncRead->setAsBlockingSyncPoint();
				instrList.push_back(syncRead);
			}
		}

#ifdef TEST_FUNCTION
		/* a sync point */
		std::shared_ptr<pfacesInstruction> instr_BlockingSyncPoint = std::make_shared<pfacesInstruction>();
		instr_BlockingSyncPoint->setAsBlockingSyncPoint();
		instrList.push_back(instr_BlockingSyncPoint);

		/* a host side function to read back the data */
		std::shared_ptr<pfacesInstruction> instr_hostTest = std::make_shared<pfacesInstruction>();
		instr_hostTest->setAsHostFunction(test_construct_symmodel, "test_construct_symmodel");
		instrList.push_back(instr_hostTest);
#endif

		if(write_symmoodel){

			/* a message */
			std::shared_ptr<pfacesInstruction> instrMsg = std::make_shared<pfacesInstruction>();
			instrMsg->setAsMessage("Writing the symbolic model ... ");
			instrList.push_back(instrMsg);	

			/* a sync point */
			std::shared_ptr<pfacesInstruction> instr_BlockingSyncPoint = std::make_shared<pfacesInstruction>();
			instr_BlockingSyncPoint->setAsBlockingSyncPoint();
			instrList.push_back(instr_BlockingSyncPoint);			

			/* host side function */
			std::shared_ptr<pfacesInstruction> instr_writeSymModel = std::make_shared<pfacesInstruction>();
			instr_writeSymModel->setAsHostFunction(write_symmodel, "write_symmodel");
			instrList.push_back(instr_writeSymModel);
		}
    }

	/* to init the function memory */
    void pFacesOmega::init_mem_construct_symmodel(){
#ifdef TEST_FUNCTION
    	// INF to all values
		size_t buff0Idx = getBufferIndex(construct_symmodel_func_name, construct_symmodel_arg_names[0], memReport);
		concrete_t* pBuff0 = (concrete_t*)dataPool[buff0Idx].first;

        size_t num_xu_concs = xu_symbols*(size_struct_xu_posts/sizeof(concrete_t));
		for (size_t i=0; i<num_xu_concs; i++){
			pBuff0[i] = inf_val;
		}
#endif	
	}
}