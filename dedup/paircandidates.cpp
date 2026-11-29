#include "paircandidates.h"

#include "deduputils.h"

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace dedup {

namespace {

/// One descriptor is 32 bytes; the four bands together cover all of it.
constexpr int kBandTables = 4;
constexpr int kBandStride = 8;
/// Bytes hashed for the exact-prefix table (same scale as a band).
constexpr int kExactBytes = 8;
/// Low 24 bits of a packed key hold the image index.
constexpr quint64 kIndexMask = 0xFFFFFFu;

quint32 fnv1a32(const uchar* data,int bytes)
{
    quint32 hash = 2166136261u;
    for(int i=0;i<bytes;++i){
        hash ^= quint32(data[i]);
        hash *= 16777619u;
    }
    return hash;
}

quint32 bandKey(const cv::Mat& row,int byteOffset)
{
    return fnv1a32(row.ptr<uchar>(0)+byteOffset,kBandStride);
}

quint64 packKey(quint32 key,int index)
{
    return (quint64(key) << 24) | quint64(index & kIndexMask);
}

/// Look up every image sharing `key` and hand each one to `visit`.
template <typename Visit>
void forEachEntry(const std::vector<quint64>& table,quint32 key,Visit visit)
{
    const quint64 low = packKey(key,0);
    auto it = std::lower_bound(table.begin(),table.end(),low);
    for(;it!=table.end()&&(*it>>24)==quint64(key);++it)
        visit(int(*it&kIndexMask));
}

} // namespace

QVector<quint32> orbFingerprintKeys(const cv::Mat& descriptors,int maxKeys)
{
    QVector<quint32> keys;
    if(descriptors.empty()||descriptors.rows<=0||descriptors.cols<kBandTables*kBandStride
        ||maxKeys<=0)
        return keys;
    const int perDescriptor = kBandTables;
    const int wanted = std::max(1,maxKeys/perDescriptor);
    const int step = std::max(1,descriptors.rows/wanted);
    keys.reserve(std::min(maxKeys,descriptors.rows*perDescriptor));
    for(int r=0;r<descriptors.rows;r+=step){
        const cv::Mat row = descriptors.row(r);
        for(int t=0;t<kBandTables;++t)
            keys.append(bandKey(row,t*kBandStride));
    }
    std::sort(keys.begin(),keys.end());
    keys.erase(std::unique(keys.begin(),keys.end()),keys.end());
    if(keys.size()>maxKeys)
        keys.resize(maxKeys);
    return keys;
}

QVector<CandidatePair> candidatePairs(const QVector<FileEntry>& a,
                                      const QVector<FileEntry>& b,
                                      int pHashRadius,int dHashRadius,
                                      const CandidateOptions& options)
{
    QVector<CandidatePair> out;
    const int aCount = int(a.size());
    const int bCount = int(b.size());
    if(aCount<=0||bCount<=0)
        return out;

    std::unordered_map<quint64,int> slotOf;      // (a<<32|b) -> index in `out`
    slotOf.reserve(size_t(aCount)*2);

    auto pairFor = [&](int ia,int ib)->CandidatePair& {
        const quint64 key = (quint64(quint32(ia))<<32)|quint64(quint32(ib));
        const auto hit = slotOf.find(key);
        if(hit!=slotOf.end())
            return out[hit->second];
        CandidatePair pair;
        pair.a = ia;
        pair.b = ib;
        pair.pHashDistance = hammingDistance(a[ia].pHash,b[ib].pHash);
        pair.dHashDistance = hammingDistance(a[ia].dHash,b[ib].dHash);
        out.append(pair);
        slotOf.emplace(key,int(out.size())-1);
        return out.last();
    };

    // ---- 1. the hashes: few pairs, and these can decide on their own.
    for(int ia=0;ia<aCount;++ia){
        for(int ib=0;ib<bCount;++ib){
            const int pd = hammingDistance(a[ia].pHash,b[ib].pHash);
            const int dd = hammingDistance(a[ia].dHash,b[ib].dHash);
            if(pd>pHashRadius&&dd>dHashRadius)
                continue;                        // neither hash agrees: not a candidate
            pairFor(ia,ib);
        }
    }

    // ---- 2. shared descriptors: the pairs no hash can see (crop, re-encode).
    // The B side is indexed; the A side only queries. Five sorted flat arrays
    // instead of five hash maps: an entry is 8 bytes, a node would be tens.
    std::vector<quint64> tables[1+kBandTables];
    {
        size_t reserve = 0;
        for(const FileEntry& entry:b)
            if(!entry.orbDescriptors.empty())
                reserve += size_t(entry.orbDescriptors.rows)*(1+kBandTables);
        for(auto& table:tables)
            table.reserve(reserve/(1+kBandTables));
    }
    for(int ib=0;ib<bCount;++ib){
        const cv::Mat& descriptors = b[ib].orbDescriptors;
        if(descriptors.empty()||descriptors.rows<=0||descriptors.cols<kBandTables*kBandStride)
            continue;
        const int rows = descriptors.rows;
        const int stepExact = std::max(1,rows/std::max(1,options.sampleDescriptorsPerImage));
        for(int r=0;r<rows;r+=stepExact){
            const cv::Mat row = descriptors.row(r);
            tables[0].push_back(packKey(fnv1a32(row.ptr<uchar>(0),kExactBytes),ib));
        }
        const int stepBand = std::max(1,rows/std::max(1,options.bandSampleDescriptors));
        for(int r=0;r<rows;r+=stepBand){
            const cv::Mat row = descriptors.row(r);
            for(int t=0;t<kBandTables;++t)
                tables[1+t].push_back(packKey(bandKey(row,t*kBandStride),ib));
        }
    }
    for(auto& table:tables){
        std::sort(table.begin(),table.end());
        table.erase(std::unique(table.begin(),table.end()),table.end());
    }

    // Votes per (A,B) pair. A key shared by too many images says nothing (a flat
    // sky, a solid background), so its group is skipped instead of voting for
    // every combination in it.
    std::unordered_map<quint64,int> votes;
    votes.reserve(size_t(aCount)*4);
    auto addVotes = [&](int ia,const std::vector<quint64>& table,quint32 key){
        const quint64 low = packKey(key,0);
        auto first = std::lower_bound(table.begin(),table.end(),low);
        auto last = first;
        while(last!=table.end()&&(*last>>24)==quint64(key))
            ++last;
        if(last-first>options.maxGroupSize)
            return;
        for(auto it=first;it!=last;++it){
            const int ib = int(*it&kIndexMask);
            ++votes[(quint64(quint32(ia))<<32)|quint64(quint32(ib))];
        }
    };
    for(int ia=0;ia<aCount;++ia){
        const cv::Mat& descriptors = a[ia].orbDescriptors;
        if(descriptors.empty()||descriptors.rows<=0||descriptors.cols<kBandTables*kBandStride)
            continue;
        const int rows = descriptors.rows;
        const int stepExact = std::max(1,rows/std::max(1,options.sampleDescriptorsPerImage));
        for(int r=0;r<rows;r+=stepExact){
            const cv::Mat row = descriptors.row(r);
            addVotes(ia,tables[0],fnv1a32(row.ptr<uchar>(0),kExactBytes));
        }
        const int stepBand = std::max(1,rows/std::max(1,options.bandSampleDescriptors));
        for(int r=0;r<rows;r+=stepBand){
            const cv::Mat row = descriptors.row(r);
            for(int t=0;t<kBandTables;++t)
                addVotes(ia,tables[1+t],bandKey(row,t*kBandStride));
        }
    }

    // Keep the best partners per A. Every voted pair is a *candidate*; the
    // caller's geometric check is what decides, so the ranking only has to put
    // the likely ones first.
    {
        std::unordered_map<int,std::vector<std::pair<int,int>>> best;   // a -> (votes,b)
        best.reserve(size_t(aCount));
        for(const auto& kv:votes){
            const int ia = int(kv.first>>32);
            const int ib = int(kv.first&0xFFFFFFFFu);
            best[ia].emplace_back(kv.second,ib);
        }
        for(auto& entry:best){
            auto& list = entry.second;
            const auto better=[](const std::pair<int,int>& x,const std::pair<int,int>& y){
                if(x.first!=y.first)
                    return x.first>y.first;      // more votes first
                return x.second<y.second;        // then by index: reproducible
            };
            if(int(list.size())>options.maxPartnersPerImage){
                std::partial_sort(list.begin(),list.begin()+options.maxPartnersPerImage,
                                  list.end(),better);
                list.resize(size_t(options.maxPartnersPerImage));
            }else{
                std::sort(list.begin(),list.end(),better);
            }
            for(const auto& vote:list){
                CandidatePair& pair = pairFor(entry.first,vote.second);
                pair.votes = vote.first;
            }
        }
    }

    std::sort(out.begin(),out.end(),[](const CandidatePair& left,const CandidatePair& right){
        if(left.votes!=right.votes)
            return left.votes>right.votes;
        const int leftScore = left.pHashDistance+left.dHashDistance;
        const int rightScore = right.pHashDistance+right.dHashDistance;
        if(leftScore!=rightScore)
            return leftScore<rightScore;
        if(left.a!=right.a)
            return left.a<right.a;
        return left.b<right.b;
    });
    return out;
}

} // namespace dedup
