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


#include "src/jazz_core/hnsw.h"

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>


#ifndef INCLUDED_JAZZ_CORE_VECTOR_DB
#define INCLUDED_JAZZ_CORE_VECTOR_DB


namespace jazz_core
{

using namespace jazz_elements;

//TODO: This is just a proposal, it has to be reviewed and approved for implementation.

/** \brief Stores one vector database using Jazz blocks owned by an existing Container.

	A database occupies one dedicated entity in Persisted's lmdb base or Volatile's deque base. The Container stores
	three kinds of Jazz blocks.

	- The manifest key contains one Tuple with scalar tensors format_version, cell_type, embedding_blocks,
	  vectors_per_block, next_id and revision. next_id and revision are uint64. The layout fields are integers.
	- A p<page> key contains one Tuple with embeddings (rank 2, shape [vectors_per_block, embedding_blocks * 512])
	  and live (rank 1, CELL_TYPE_BYTE_BOOLEAN). Validate both tensors when the page loads and replace them together.
	- An m<id> key contains the caller's metadata Tuple directly. It can contain an external ID,
	  URL or other fields. A vector needs no metadata read during scoring.

	The numbers in keys are unsigned decimal. IDs start at zero and are never reused. For a database with R
	vectors per block, a vector ID maps to page id / R and row id % R, even after other rows are removed.

	Use one VectorStorage per entity and route changes through it. Concurrent access to a Persisted backend
	also requires normal LMDB locking or equivalent serialization by the existing service.
*/
class VectorStorage {
	struct CachedPage;

	public:

		using Id = uint64_t;
		using PageId = uint64_t;

		static constexpr int CELLS_PER_EMBEDDING_BLOCK = 512;
		static constexpr int FORMAT_VERSION = 1;

		struct Layout {
			int cell_type;				///< CELL_TYPE_SINGLE or CELL_TYPE_BFLOAT16.
			int embedding_blocks;		///< Number of 512-element units per embedding.
			int vectors_per_block;		///< Number of rows allocated in one page.
		};

		struct Manifest {
			int format_version;
			Layout layout;
			Id next_id;					///< Upper bound for reserved IDs, including holes and tombstones.
			uint64_t revision;			///< Changes before a mutation can publish a new page.
		};

		struct Address {
			PageId page;
			int row;
		};

		/** \brief Pins an immutable page obtained from the Container.

			Container::get() copies the full block into a Jazz transaction on a cache miss. The page's two
			child Block pointers alias that transaction via Tuple::get_block(). After the page is pinned,
			each row is a pointer into the embedding tensor at row * range.dim[0], in cells.

			The pointers remain valid until this view is reset or destroyed and the backing Container must
			outlive it. A view can retain an old page after a write. Use its ReadSession for a consistent
			view of the database. Row accessors assume an acquired page, a valid row and matching precision.
		*/
		class PageView {

			public:

				PageView() noexcept;
			   ~PageView();

				PageView(PageView &&) noexcept;
				PageView &operator=(PageView &&) noexcept;
				PageView(const PageView &) = delete;
				PageView &operator=(const PageView &) = delete;

				const Block *block() const noexcept;		///< The rank-2 embeddings block inside the page Tuple.
				bool live(int row) const noexcept;			///< Live rows are eligible to be returned by search.
				const float *row_float32(int row) const noexcept;
				const ff_fp16 *row_bf16(int row) const noexcept;

			private:

				friend class VectorStorage;
				std::shared_ptr<const CachedPage> p_page;
		};

		/** \brief Holds a stable database view for one search or index rebuild.

			A session holds the storage read lock until destroyed. It must end before its storage is destroyed.
			Retain a PageView to reuse its page or keep one row valid while acquiring another page. Missing
			pages below next_id can be holes.
		*/
		class ReadSession {

			public:

				ReadSession() noexcept;
			   ~ReadSession();

				ReadSession(const ReadSession &) = delete;
				ReadSession &operator=(const ReadSession &) = delete;

				const Manifest &manifest() const noexcept;
				// Compute the address of a reserved ID. Liveness is checked against the page.
				StatusCode locate(Id id, Address &address) const noexcept;
				StatusCode get_page(PageId page, PageView &view) const;

				/** \brief Fetch metadata for a live ID. The caller releases p_txn through its p_owner.
				*/
				StatusCode get_metadata(Id id, pTransaction &p_txn) const;

			private:

				friend class VectorStorage;
				const VectorStorage *p_storage = nullptr;
				std::shared_lock<std::shared_mutex> lock;
		};

		/** \param backing   Existing block owner and key-value Container.
			\param entity    Its storage locator with base and entity set, and key empty.
			\param cache_pages Number of page transactions retained between reads. Zero disables retention.
		*/
		VectorStorage(Container &backing, const Locator &entity, size_t cache_pages);
	   ~VectorStorage();

		VectorStorage(const VectorStorage &) = delete;
		VectorStorage &operator=(const VectorStorage &) = delete;

		/** \brief Create a new entity and manifest using the backing Container.

			Validate the type, dimensions and complete page size against Jazz's Block limits before allocating.
		*/
		StatusCode create(const Layout &layout);

		/** \brief Read and validate an existing manifest before opening it.
		*/
		StatusCode open();

		/** \brief Bind an unused session to this open storage.
		*/
		StatusCode begin_read(ReadSession &session) const;

		/** \brief Add a rank-1 embedding of the configured type and width and its metadata Tuple.

			Serialize writers. Store the advanced next_id and revision first, then the metadata, then the
			replacement page with its new live row. The page write publishes the row. A failed insert may
			leave an unused ID or orphan metadata, which is invisible to readers without a live row.
			Build each replacement through the backing Container, finalize its block hash and drop the old
			cache entry after publication. Outstanding views keep their old transaction alive.
		*/
		StatusCode append(const Block &embedding, const Tuple &metadata, Id &id);

		/** \brief Tombstone a live row, preserving its ID and slot.

			Advance the revision, publish the replacement page with the live bit cleared, then clean up
			the metadata key. Once the tombstone is stored the row is removed, even if cleanup must be retried.
			The old row bytes may still serve graph traversal until the HNSW index is updated or rebuilt.
		*/
		StatusCode remove(Id id);

	private:

		struct CachedPage {
			CachedPage();
		   ~CachedPage();						///< Release p_txn through p_txn->p_owner.

			pTransaction p_txn = nullptr;
			const Block *p_vectors = nullptr;	///< Child aliases of the page Tuple.
			const Block *p_live = nullptr;
		};

		Locator manifest_locator() const noexcept;
		Locator page_locator(PageId page) const noexcept;
		Locator metadata_locator(Id id) const noexcept;
		StatusCode load_page(PageId page, PageView &view) const;
		StatusCode store_manifest(const Manifest &manifest);
		void invalidate_page(PageId page);

		Container &backing;
		const Locator entity;
		const size_t cache_pages;
		Manifest descriptor {};
		bool opened = false;

		mutable std::shared_mutex storage_lock;	///< Search sessions take a shared lock. Writers take an exclusive lock.
		mutable std::mutex cache_lock;			///< Acquired after storage_lock.
		mutable std::unordered_map<PageId, std::shared_ptr<const CachedPage>> pages;
};


/** \brief BaseAPI adapter for named vector databases with an HNSW index per database.

	The adapter delegates storage to VectorStorage and registers the vdb base. It opens the backing manifest
	on demand and reuses open databases and cached pages. HNSW is a derived index over vector IDs. The future
	adapter must match its graph revision to the storage snapshot, update or rebuild a stale graph, and exclude
	tombstones from returned hits. Metadata is fetched separately by ID after search.

	The backend is chosen for this adapter. Use the existing Persisted or Volatile service for blocks,
	transactions and their lifetime. The existing HNSW implementation will be bound in vector_db.cpp.
*/
class VectorDB : public BaseAPI {

	public:

		enum class BackingStore { Persisted, Volatile };

		struct DotKernels {
			size_t cells_per_call = 0;
			CpuMagic::Float32DotProduct float32 = nullptr;
			CpuMagic::BFloat16DotProduct bf16 = nullptr;
		};

		/** \brief Resolve the matching CpuMagic specialization before search.

			The manifest supplies the dimension at runtime. The resolver can bind a compiled specialization
			for the full dimension or bind the 512-element specialization and let HNSW sum its tiles.
			BF16 storage can open even when there is no BF16 kernel. A BF16 search then returns
			SERVICE_ERROR_NOT_APPLICABLE.
		*/
		using ResolveKernels = StatusCode (*)(const VectorStorage::Layout &layout, DotKernels &kernels);

		VectorDB(pLogger a_logger, pConfigFile a_config, pChannels a_channels, pVolatile a_volatile, pPersisted a_persisted,
				 ResolveKernels a_resolve, size_t a_page_cache_limit, BackingStore a_backend = BackingStore::Persisted);
	   ~VectorDB();

		VectorDB(const VectorDB &) = delete;
		VectorDB &operator=(const VectorDB &) = delete;

		pChar const id() override;
		StatusCode start() override;
		StatusCode shut_down() override;
		void base_names(BaseNames &base_names) override;

		StatusCode create(const Name &database, const VectorStorage::Layout &layout);
		StatusCode append(const Name &database, const Block &embedding, const Tuple &metadata, VectorStorage::Id &id);
		StatusCode remove(const Name &database, VectorStorage::Id id);
		StatusCode get_metadata(pTransaction &p_txn, const Name &database, VectorStorage::Id id);

		/** \brief Query HNSW with a rank-1 embedding. Return a flat Tuple of id (UINT64) and score (SINGLE).

			Score is the inner product, with larger scores ranked first. The caller owns the returned Jazz
			transaction and releases it through its p_owner.
		*/
		StatusCode search(pTransaction &p_txn, const Name &database, const Block &query, int limit);

		using BaseAPI::get;
		using BaseAPI::remove;

		StatusCode get(pTransaction &p_txn, Locator &what) override;			///< Read manifest or metadata at v<id>.
		StatusCode remove(Locator &where) override;							///< Tombstone the vector at v<id>.
		StatusCode exec(pTransaction &p_txn, Locator &function, pTuple p_args) override;	///< search with embedding and limit items.

	private:

		struct OpenDatabase;	///< One VectorStorage, bound kernels and the corresponding HNSW index and revision.

		StatusCode get_database(const Name &name, std::shared_ptr<OpenDatabase> &database);
		Locator database_locator(const Name &name) const noexcept;

		const ResolveKernels resolve;
		const size_t page_cache_limit;
		const BackingStore backend;
		std::mutex databases_lock;
		std::unordered_map<String, std::shared_ptr<OpenDatabase>> databases;
};
typedef VectorDB *pVectorDB;	///< A pointer to a VectorDB.


} // namespace jazz_core


#endif // ifndef INCLUDED_JAZZ_CORE_VECTOR_DB
