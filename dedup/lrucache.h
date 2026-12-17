#ifndef DEDUP_LRUCACHE_H
#define DEDUP_LRUCACHE_H

/**
 * @file lrucache.h
 * @brief The small LRU used by the dedup window's per-pair image cache.
 *
 * Moved out of gallery_info's `utils.h` together with the dedup module
 * (MERGE-01): the window header stores one as a member, so the template is part
 * of the module's public surface now. gallery_info's `utils.h` includes this
 * header instead of defining its own copy - two definitions in one translation
 * unit would be a redefinition, and `main.cpp` includes both headers.
 */

#include <cstddef>
#include <functional>
#include <list>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>

template <
    typename Key,          // Cache key type
    typename Value,        // Cached value type (supports custom types)
    auto Capacity,         // Cache capacity (as a non-type template parameter, determined at compile time)
    typename KeyHasher = std::hash<Key>,
    typename KeyEqual = std::equal_to<Key>
    >
class LRUCache {
    static_assert(Capacity > 0, "LRUCache capacity must be greater than 0");

private:
    using Node = typename std::pair<Key, Value>;

    // 1. Doubly linked list: maintain access sequence. The head is the most recently used, and the tail is the least used.
    std::list<Node> lruList;

    // 2. Hash table: implement O(1) lookup. A map that stores keys -> linked list iterators.
    std::unordered_map<Key, typename std::list<Node>::iterator, KeyHasher, KeyEqual> cacheMap;

public:
    LRUCache() = default;

    // Get elements from cache
    // If hit, moves the element to the head of the linked list (marked as recently used) and returns a reference to the value
    Value& get(const Key& key) {
        auto it = cacheMap.find(key);
        if (it == cacheMap.end()) {
            throw std::out_of_range("Key not found in LRUCache");
        }

        // Move the visited node to the head of the linked list
        lruList.splice(lruList.begin(), lruList, it->second);
        return it->second->second;
    }

    // Put a key-value pair
    std::optional<Key> put(const Key& key, const Value& value) {
        auto it = cacheMap.find(key);
        std::optional<Key> ret;
        // 1. If the key already exists, update the value and move it to the head of the table
        if (it != cacheMap.end()) {
            it->second->second = value;
            lruList.splice(lruList.begin(), lruList, it->second);
            return ret;
        }

        // 2. If the key does not exist, insert a new node
        // First check whether the capacity is full
        if (cacheMap.size() >= Capacity) {
            // The capacity is full, the tail element (the longest unused element) is eliminated.
            auto& oldestNode = lruList.back();
            cacheMap.erase(oldestNode.first); // Remove from hash table
            ret = oldestNode.first;
            lruList.pop_back();               // Remove from linked list
        }

        // Insert a new node into the head of the linked list and record its position in the hash table
        lruList.push_front({key, value});
        cacheMap[key] = lruList.begin();
        return ret;
    }
    bool hasKey(const Key& key) {
        auto it = cacheMap.find(key);
        if(it != cacheMap.end()){
            lruList.splice(lruList.begin(), lruList, it->second);
            return true;
        }
        else
            return false;
    }
    /*
     * Remove only one key (leaving other items untouched).
     * When the cache table records "already cached" but the matrix has actually been released, this entry needs to be removed accurately -
     * Using clear() will clear the entire LRU together, causing every subsequent picture to be re-decoded.
     */
    bool erase(const Key& key) {
        auto it = cacheMap.find(key);
        if (it == cacheMap.end()) return false;
        lruList.erase(it->second);
        cacheMap.erase(it);
        return true;
    }
    // Helper function: Check if cache is empty
    bool empty() const { return cacheMap.empty(); }

    // Auxiliary function: get the current number of elements
    size_t size() const { return cacheMap.size(); }
    void clear() noexcept {
        cacheMap.clear();
        lruList.clear();
    }
};

#endif // DEDUP_LRUCACHE_H
