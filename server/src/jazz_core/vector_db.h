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

		using Id = uint64_t;		///< Stable vector ID, assigned in increasing order and never reused.
		using PageId = uint64_t;		///< Zero-based index of a page within the database.

		static constexpr int CELLS_PER_EMBEDDING_BLOCK = 512;	///< Number of cells in one unit of embedding width.
		static constexpr int FORMAT_VERSION = 1;				///< Supported storage format version.

		/** \brief Fixed embedding type and page dimensions for a database. */
		struct Layout {
			int cell_type;				///< CELL_TYPE_SINGLE or CELL_TYPE_BFLOAT16.
			int embedding_blocks;		///< Number of 512-element units per embedding.
			int vectors_per_block;		///< Number of rows allocated in one page.
		};

		/** \brief Persistent database descriptor stored in the manifest Tuple. */
		struct Manifest {
			int format_version;			///< Storage format version recorded with the database.
			Layout layout;				///< Embedding type and page dimensions recorded at creation.
			Id next_id;					///< Upper bound for reserved IDs, including holes and tombstones.
			uint64_t revision;			///< Changes before a mutation can publish a new page.
		};

		/** \brief Location of a vector slot within the page layout. */
		struct Address {
			PageId page;	///< Page containing the slot.
			int row;		///< Zero-based row within the page.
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

				PageView() noexcept;	///< Construct an empty view.
			   ~PageView();			///< Release this view's pin on the page, if held.

				PageView(PageView &&) noexcept;					///< Transfer the source view's page pin.

				/** \brief Replace this view's page pin with the source view's pin.
					\return This view after the transfer.
				*/
				PageView &operator=(PageView &&) noexcept;
				PageView(const PageView &) = delete;				///< Page views are move-only.
				PageView &operator=(const PageView &) = delete;	///< Page views are move-only.

				/** \return Borrowed pointer to the rank-2 embeddings block in the acquired page Tuple. */
				const Block *block() const noexcept;

				/** \brief Check whether a row in the acquired page is eligible for search results.
					\param row Valid zero-based row index in the page.
					\return True if the row is live.
				*/
				bool live(int row) const noexcept;

				/** \brief Access a row in an acquired FP32 page.
					\param row Valid zero-based row index in the page.
					\return Borrowed pointer to the first cell of the row.
				*/
				const float *row_float32(int row) const noexcept;

				/** \brief Access a row in an acquired BF16 page.
					\param row Valid zero-based row index in the page.
					\return Borrowed pointer to the first cell of the row.
				*/
				const ff_fp16 *row_bf16(int row) const noexcept;

			private:

				friend class VectorStorage;
				std::shared_ptr<const CachedPage> p_page;	///< Pin that keeps the page transaction alive.
		};

		/** \brief Holds a stable database view for one search or index rebuild.

			A session holds the storage read lock until destroyed. It must end before its storage is destroyed.
			Retain a PageView to reuse its page or keep one row valid while acquiring another page. Missing
			pages below next_id can be holes.
		*/
		class ReadSession {

			public:

				ReadSession() noexcept;	///< Construct an unbound session.
			   ~ReadSession();			///< Release the storage read lock, if held.

				ReadSession(const ReadSession &) = delete;				///< Sessions cannot be copied.
				ReadSession &operator=(const ReadSession &) = delete;	///< Sessions cannot be copied.

				/** \return Borrowed manifest reference held stable by the bound session. */
				const Manifest &manifest() const noexcept;

				/** \brief Compute the slot of a reserved ID in the bound session.

					Use the page to check liveness.

					\param id Vector ID to locate.
					\param address Receives the page and row on success.
					\return SERVICE_NO_ERROR for a reserved ID, or an error status if the ID is outside the reserved range.
				*/
				StatusCode locate(Id id, Address &address) const noexcept;

				/** \brief Acquire a page from the bound session.
					\param page Index of the page to acquire.
					\param view Receives the pinned page on success.
					\return SERVICE_NO_ERROR on success, or an error status if the page is absent or cannot be loaded.
				*/
				StatusCode get_page(PageId page, PageView &view) const;

				/** \brief Fetch metadata for a live ID in the bound session.
					\param id ID of the live vector.
					\param p_txn Receives the metadata transaction on success. The caller releases it through its p_owner.
					\return SERVICE_NO_ERROR on success, or an error status if the vector is absent or the read fails.
				*/
				StatusCode get_metadata(Id id, pTransaction &p_txn) const;

			private:

				friend class VectorStorage;
				const VectorStorage *p_storage = nullptr;		///< Borrowed storage, which must outlive the session.
				std::shared_lock<std::shared_mutex> lock;		///< Shared storage lock held for the bound session.
		};

		/** \brief Bind storage to a backend entity.
			\param backing   Existing block owner and key-value Container. It must outlive the storage and its page views.
			\param entity    Its storage locator with base and entity set, and key empty.
			\param cache_pages Number of page transactions retained between reads. Zero disables retention.
		*/
		VectorStorage(Container &backing, const Locator &entity, size_t cache_pages);
	   ~VectorStorage();	///< Release the storage's references to cached pages.

		VectorStorage(const VectorStorage &) = delete;				///< Storage instances cannot be copied.
		VectorStorage &operator=(const VectorStorage &) = delete;	///< Storage instances cannot be copied.

		/** \brief Create a new entity and manifest using the backing Container.

			Validate the type, dimensions and complete page size against Jazz's Block limits before allocating.

			\param layout Embedding type and dimensions for the new database.
			\return SERVICE_NO_ERROR on success, or an error status if validation or creation fails.
		*/
		StatusCode create(const Layout &layout);

		/** \brief Read and validate an existing manifest before opening it.
			\return SERVICE_NO_ERROR on success, or an error status if the manifest cannot be read or is invalid.
		*/
		StatusCode open();

		/** \brief Bind an unused session to this open storage.
			\param session Unbound session that acquires the storage read lock on success.
			\return SERVICE_NO_ERROR on success, or an error status if the session cannot be bound.
		*/
		StatusCode begin_read(ReadSession &session) const;

		/** \brief Add a rank-1 embedding of the configured type and width and its metadata Tuple.

			Serialize writers. Store the advanced next_id and revision first, then the metadata, then the
			replacement page with its new live row. The page write publishes the row. A failed insert may
			leave an unused ID or orphan metadata, which is invisible to readers without a live row.
			Build each replacement through the backing Container, finalize its block hash and drop the old
			cache entry after publication. Outstanding views keep their old transaction alive.

			\param embedding Rank-1 block matching the configured cell type and embedding width.
			\param metadata Caller-owned Tuple stored under the assigned ID.
			\param id Receives the ID of the published row on success.
			\return SERVICE_NO_ERROR on success, or an error status if validation or storage fails.
		*/
		StatusCode append(const Block &embedding, const Tuple &metadata, Id &id);

		/** \brief Tombstone a live row, preserving its ID and slot.

			Advance the revision, publish the replacement page with the live bit cleared, then clean up
			the metadata key. Once the tombstone is stored the row is removed, even if cleanup must be retried.
			The old row bytes may still serve graph traversal until the HNSW index is updated or rebuilt.

			\param id ID of the live vector to remove.
			\return SERVICE_NO_ERROR on success, or an error status if the row is absent or a storage operation fails.
		*/
		StatusCode remove(Id id);

	private:

		/** \brief Owns an immutable page transaction and aliases its child blocks. */
		struct CachedPage {
			CachedPage();						///< Construct an empty cache entry.
		   ~CachedPage();						///< Release p_txn through p_txn->p_owner.

			pTransaction p_txn = nullptr;		///< Owned transaction containing the page Tuple.
			const Block *p_vectors = nullptr;	///< Borrowed embeddings block in the page Tuple.
			const Block *p_live = nullptr;		///< Borrowed row liveness block in the page Tuple.
		};

		/** \return Locator for the manifest key in the backing entity. */
		Locator manifest_locator() const noexcept;

		/** \brief Derive the locator for an embeddings and liveness page.
			\param page Page index to encode in the key.
			\return Locator for the page Tuple in the backing entity.
		*/
		Locator page_locator(PageId page) const noexcept;

		/** \brief Derive the locator for a vector's metadata.
			\param id Vector ID to encode in the key.
			\return Locator for the metadata Tuple in the backing entity.
		*/
		Locator metadata_locator(Id id) const noexcept;

		/** \brief Pin a cached page or load and validate it from the backing Container.
			The caller holds the storage lock.

			\param page Index of the page to load.
			\param view Receives the pinned page on success.
			\return SERVICE_NO_ERROR on success, or an error status if the page cannot be read or is invalid.
		*/
		StatusCode load_page(PageId page, PageView &view) const;

		/** \brief Write a manifest Tuple to the backing entity.
			\param manifest Descriptor to encode and store.
			\return SERVICE_NO_ERROR on success, or an error status if the manifest cannot be stored.
		*/
		StatusCode store_manifest(const Manifest &manifest);

		/** \brief Drop the cache reference to a page. Outstanding views retain their pins.
			\param page Index of the page to evict.
		*/
		void invalidate_page(PageId page);

		Container &backing;				///< Borrowed owner of the database blocks and transactions.
		const Locator entity;			///< Backing base and entity with an empty key.
		const size_t cache_pages;		///< Maximum number of pages retained between reads.
		Manifest descriptor {};			///< Current manifest, protected by storage_lock.
		bool opened = false;			///< Whether the storage has a validated manifest.

		mutable std::shared_mutex storage_lock;	///< Search sessions take a shared lock. Writers take an exclusive lock.
		mutable std::mutex cache_lock;			///< Acquired after storage_lock.
		mutable std::unordered_map<PageId, std::shared_ptr<const CachedPage>> pages;	///< Cached page pins, protected by cache_lock.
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

		/** \brief Selects the Container that stores the adapter's databases. */
		enum class BackingStore {
			Persisted,	///< Store databases in the Persisted service's lmdb base.
			Volatile	///< Store databases in the Volatile service's deque base.
		};

		/** \brief Dot product kernels bound for one embedding layout. */
		struct DotKernels {
			size_t cells_per_call = 0;						///< Number of cells each call consumes from each vector.
			CpuMagic::Float32DotProduct float32 = nullptr;	///< Float32 kernel, or null if unbound.
			CpuMagic::BFloat16DotProduct bf16 = nullptr;		///< BF16 kernel, or null if unbound.
		};

		/** \brief Resolve the matching CpuMagic specialization before search.

			The manifest supplies the dimension at runtime. The resolver can bind a compiled specialization
			for the full dimension or bind the 512-element specialization and let HNSW sum its tiles.
			BF16 storage can open even when there is no BF16 kernel. A BF16 search then returns
			SERVICE_ERROR_NOT_APPLICABLE.
		*/
		using ResolveKernels = StatusCode (*)(const VectorStorage::Layout &layout, DotKernels &kernels);

		/** \brief Configure the adapter without starting it. The caller-owned services must outlive the adapter.

			\param a_logger Logger used by BaseAPI.
			\param a_config Configuration used by BaseAPI.
			\param a_channels Channels service used by BaseAPI.
			\param a_volatile Volatile service used by BaseAPI and available for database storage.
			\param a_persisted Persisted service used by BaseAPI and available for database storage.
			\param a_resolve Callback that binds dot product kernels for a database layout.
			\param a_page_cache_limit Number of page transactions retained per database. Zero disables retention.
			\param a_backend Service selected to store the databases.
		*/
		VectorDB(pLogger a_logger, pConfigFile a_config, pChannels a_channels, pVolatile a_volatile, pPersisted a_persisted,
				 ResolveKernels a_resolve, size_t a_page_cache_limit, BackingStore a_backend = BackingStore::Persisted);
	   ~VectorDB();

		VectorDB(const VectorDB &) = delete;
		VectorDB &operator=(const VectorDB &) = delete;

		pChar const id() override;
		StatusCode start() override;
		StatusCode shut_down() override;
		void base_names(BaseNames &base_names) override;

		/** \brief Create the storage entity and manifest for a new database.

			\param database Name of the database to create.
			\param layout Embedding type, width and page capacity, subject to the Jazz Block limits.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode create(const Name &database, const VectorStorage::Layout &layout);

		/** \brief Store an embedding and its metadata under a new ID.

			\param database Name of an existing database.
			\param embedding Rank-1 embedding matching the database's cell type and width.
			\param metadata Tuple to store with the vector. The caller retains ownership of both inputs.
			\param id Receives the vector ID on success.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode append(const Name &database, const Block &embedding, const Tuple &metadata, VectorStorage::Id &id);

		/** \brief Tombstone a live vector and clean up its metadata.

			\param database Name of an existing database.
			\param id ID of the live vector to remove.
			\return SERVICE_NO_ERROR on success or an error code. A published tombstone survives a metadata cleanup failure.
		*/
		StatusCode remove(const Name &database, VectorStorage::Id id);

		/** \brief Fetch the metadata Tuple for a live vector.

			\param p_txn Receives the transaction on success. The caller releases it through its p_owner.
			\param database Name of an existing database.
			\param id ID of the live vector whose metadata is requested.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode get_metadata(pTransaction &p_txn, const Name &database, VectorStorage::Id id);

		/** \brief Query HNSW with a rank-1 embedding. Return a flat Tuple of id (UINT64) and score (SINGLE).

			Score is the inner product, with larger scores ranked first. The caller owns the returned Jazz
			transaction and releases it through its p_owner.

			\param p_txn Receives the result transaction on success.
			\param database Name of an existing database.
			\param query Rank-1 embedding matching the database's cell type and width.
			\param limit Maximum number of hits to return.
			\return SERVICE_NO_ERROR on success, SERVICE_ERROR_NOT_APPLICABLE if a BF16 search has no BF16 kernel,
					or another error code.
		*/
		StatusCode search(pTransaction &p_txn, const Name &database, const Block &query, int limit);

		using BaseAPI::get;
		using BaseAPI::remove;

		/** \brief Read a database manifest or a live vector's metadata through the vdb base.

			\param p_txn Receives the transaction on success. The caller releases it through its p_owner.
			\param what Locator for the database manifest or metadata at a key formed by v followed by the decimal vector ID.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode get(pTransaction &p_txn, Locator &what) override;

		/** \brief Tombstone a vector through the vdb base.

			\param where Locator naming the database and a key formed by v followed by the decimal vector ID.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode remove(Locator &where) override;

		/** \brief Execute a vector search through the vdb base.

			\param p_txn Receives the result transaction on success. The caller releases it through its p_owner.
			\param function Locator naming the database and the search operation.
			\param p_args Caller-owned Tuple containing the embedding and limit items accepted by search().
			\return The status from search(), or an error code if the request is invalid.
		*/
		StatusCode exec(pTransaction &p_txn, Locator &function, pTuple p_args) override;

	private:

		struct OpenDatabase;	///< One VectorStorage, bound kernels and the corresponding HNSW index and revision.

		/** \brief Reuse a cached database or open its manifest and cache the database state.

			\param name Name of an existing database.
			\param database Receives shared ownership of the opened database on success.
			\return SERVICE_NO_ERROR on success or an error code.
		*/
		StatusCode get_database(const Name &name, std::shared_ptr<OpenDatabase> &database);

		/** \brief Build the storage locator for a database in the selected backend.

			\param name Database name whose storage entity is requested.
			\return A locator with the backend base and database entity set and an empty key.
		*/
		Locator database_locator(const Name &name) const noexcept;

		const ResolveKernels resolve;	///< Callback that binds kernels for an embedding layout.
		const size_t page_cache_limit;	///< Maximum number of retained page transactions per open database.
		const BackingStore backend;		///< Backend selected for database storage.
		std::mutex databases_lock;		///< Protects the open database map.
		std::unordered_map<String, std::shared_ptr<OpenDatabase>> databases;	///< Open database states keyed by name.
};
typedef VectorDB *pVectorDB;	///< A pointer to a VectorDB.


} // namespace jazz_core


#endif // ifndef INCLUDED_JAZZ_CORE_VECTOR_DB
