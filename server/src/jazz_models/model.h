/* Jazz (c) 2018-2026 kaalam.ai (The Authors of Jazz), using (under the same license):

	1. Biomodelling - The AATBlockQueue class (c) Jacques Basaldúa, 2009-2012 licensed
	  exclusively for the use in the Jazz server software.

	  Copyright 2009-2012 Jacques Basaldúa

	2. BBVA - Jazz: A lightweight analytical web server for data-driven applications.

      Copyright 2016-2017 Banco Bilbao Vizcaya Argentaria, S.A.

      This product includes software developed at

      BBVA (https://www.bbva.com/)

	3. LMDB, Copyright 2011-2017 Howard Chu, Symas Corp. All rights reserved.

	  Licensed under http://www.OpenLDAP.org/license.html


	  Licensed under the Apache License, Version 2.0 (the "License");
	you may not use this file except in compliance with the License.
	You may obtain a copy of the License at

	  http://www.apache.org/licenses/LICENSE-2.0

	  Unless required by applicable law or agreed to in writing, software
	distributed under the License is distributed on an "AS IS" BASIS,
	WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
	See the License for the specific language governing permissions and
	limitations under the License.
*/


#include "src/jazz_models/sem_space.h"

#if defined CATCH_TEST
#ifndef INCLUDED_JAZZ_CATCH2
#define INCLUDED_JAZZ_CATCH2

#include "src/catch2/catch.hpp"

#endif
#endif


#ifndef INCLUDED_JAZZ_MODELS_MODEL
#define INCLUDED_JAZZ_MODELS_MODEL


/** \brief Model: The abstract model.

//TODO: A model is not a Container and not even a Service. The imbecilic <-

*/

namespace jazz_models
{

using namespace jazz_elements;


/** \brief Model: A Space of Concepts.
*/
class Model : public Service {

//TODO: A Model has entrypoints http://localhost:8888/jazz_reference/api_ref_model.html#models-in-modelsapi
//TODO: Every Model supports run and id (Document that)
//TODO: A model is no longer a base in the ModelAPI, it is an entity. Review all doc and update.

	public:

		Model(pLogger a_logger, pConfigFile a_config);
	   ~Model();

		StatusCode start	();
		StatusCode shut_down();
};
typedef Model *pModel;		///< A pointer to a Model

} // namespace jazz_models

#endif // ifndef INCLUDED_JAZZ_MODELS_MODEL
