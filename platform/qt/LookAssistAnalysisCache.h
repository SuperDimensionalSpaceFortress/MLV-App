#ifndef LOOK_ASSIST_ANALYSIS_CACHE_H
#define LOOK_ASSIST_ANALYSIS_CACHE_H

#include "../../src/batch/LookAssistAnalysis.h"

#include <QList>
#include <QString>
#include <list>
#include <memory>

namespace lookassist {

struct LookAssistAnalysisCacheKey
{
    const void *receiptIdentity = nullptr;
    QString clipFileName;
    QString sourceIdentity;
    int analysisFrame = 0;
    int dualIsoMode = 0;
    int flavorId = 0;
    bool dynamicEnabled = false;
    bool recoveryBlocked = false;
    QList<int> probeInputs;
    int rawLevelsSource = 0;
    int rawBlack = -1;
    int rawWhite = -1;
    bool baselineValid = false;
    int baselineExposure = 0;
    int baselineContrast = 0;
    int baselinePivot = 75;
    int baselineTemperature = 6000;
    int baselineTint = 0;
    int baselineVibrance = 0;
    int baselineShadows = 0;
    int baselineHighlights = 0;
    int baselineRawBlack = -1;
    int baselineRawWhite = -1;
    int baselineChromaSmooth = 0;
    double baselineStretchX = 1.0;
    double baselineStretchY = 1.0;
    QString baselineGradationCurve;
    QString inputCurve;

    bool operator==( const LookAssistAnalysisCacheKey &other ) const
    {
        return receiptIdentity == other.receiptIdentity
            && clipFileName == other.clipFileName
            && sourceIdentity == other.sourceIdentity
            && analysisFrame == other.analysisFrame
            && dualIsoMode == other.dualIsoMode
            && flavorId == other.flavorId
            && dynamicEnabled == other.dynamicEnabled
            && recoveryBlocked == other.recoveryBlocked
            && probeInputs == other.probeInputs
            && rawLevelsSource == other.rawLevelsSource
            && rawBlack == other.rawBlack
            && rawWhite == other.rawWhite
            && baselineValid == other.baselineValid
            && baselineExposure == other.baselineExposure
            && baselineContrast == other.baselineContrast
            && baselinePivot == other.baselinePivot
            && baselineTemperature == other.baselineTemperature
            && baselineTint == other.baselineTint
            && baselineVibrance == other.baselineVibrance
            && baselineShadows == other.baselineShadows
            && baselineHighlights == other.baselineHighlights
            && baselineRawBlack == other.baselineRawBlack
            && baselineRawWhite == other.baselineRawWhite
            && baselineChromaSmooth == other.baselineChromaSmooth
            && baselineStretchX == other.baselineStretchX
            && baselineStretchY == other.baselineStretchY
            && baselineGradationCurve == other.baselineGradationCurve
            && inputCurve == other.inputCurve;
    }
};

struct LookAssistCurveInputs;   // DynamicLookAssistSampler.h

struct LookAssistAnalysisCacheEntry
{
    LookAssistAnalysisCacheKey key;
    int representativeFrame = -1;
    bool dependsOnDynamic = false;
    bool safetyFallback = false;
    QString warning;
    QString sceneName;
    int sceneId = 0;
    QString appliedFlavorName;
    int exposure = 0;
    int contrast = 0;
    int pivot = 75;
    int temperature = 6000;
    int tint = 0;
    int vibrance = 0;
    int shadows = 0;
    int highlights = 0;
    int rawBlack = -1;
    int rawWhite = -1;
    int rawLevelsSource = 0;
    int chromaSmooth = 0;
    bool chromaSmoothAutoApplied = false;
    QString gradationCurve;
    QString restoreCurve;
    QString keyframesSerialized;
    // What the export's solver would have sampled the curve with; null when this grade is not one of that solver. It stays with
    // the entry, so a sampling that was cancelled starts again from the same inputs.
    std::shared_ptr<const LookAssistCurveInputs> curveInputs;
    LookAssistWhiteBalanceBounds wbBounds;
    int baseTemperature = 6000;
    int baseTint = 0;
    bool autoWhiteBalanceValid = false;
    QString autoWhiteBalanceSource;
    QString autoWhiteBalanceDecision;
};

/*! Resolves key RAW levels so auto-owned levels key on 0 (matching baseline round-trip) while user-owned levels key on their exact values. */
inline void resolveAnalysisCacheKeyRawLevels( bool userOwnsBlack,
                                              bool userOwnsWhite,
                                              int rawBlack,
                                              int rawWhite,
                                              int *outKeyBlack,
                                              int *outKeyWhite )
{
    if( outKeyBlack ) *outKeyBlack = userOwnsBlack ? rawBlack : 0;
    if( outKeyWhite ) *outKeyWhite = userOwnsWhite ? rawWhite : 0;
}

/*! Applies cached RAW levels only to channels the user does not own, leaving user-owned levels untouched. */
inline void applyCachedRawLevels( const LookAssistAnalysisCacheEntry &cached,
                                  bool userOwnsBlack,
                                  bool userOwnsWhite,
                                  int currentBlack,
                                  int currentWhite,
                                  int currentSource,
                                  int *outBlack,
                                  int *outWhite,
                                  int *outSource,
                                  int *outSliderBlack,
                                  int *outSliderWhite )
{
    if( outBlack ) *outBlack = !userOwnsBlack ? cached.rawBlack : currentBlack;
    if( outWhite ) *outWhite = !userOwnsWhite ? cached.rawWhite : currentWhite;
    if( outSource ) *outSource = ( !userOwnsBlack && !userOwnsWhite ) ? cached.rawLevelsSource : currentSource;
    if( outSliderBlack ) *outSliderBlack = !userOwnsBlack ? cached.rawBlack : -1;
    if( outSliderWhite ) *outSliderWhite = !userOwnsWhite ? cached.rawWhite : -1;
}

class LookAssistAnalysisCache
{
public:
    static constexpr int kDefaultCapacity = 256;

    explicit LookAssistAnalysisCache( int capacity = kDefaultCapacity )
        : m_capacity( capacity > 0 ? capacity : kDefaultCapacity )
    {
    }

    int capacity() const { return m_capacity; }
    int size() const { return static_cast<int>( m_entries.size() ); }
    void clear() { m_entries.clear(); }

    void insert( const LookAssistAnalysisCacheEntry &entry )
    {
        if( !entry.key.receiptIdentity ) return;
        for( auto it = m_entries.begin(); it != m_entries.end(); ++it )
        {
            if( it->key.receiptIdentity == entry.key.receiptIdentity )
            {
                m_entries.erase( it );
                break;
            }
        }
        // Floor recovery may consult the optional model on each solve.
        // Evict an older decision for this receipt, but never replay a
        // fallback across model installation, removal or replacement.
        if( entry.safetyFallback ) return;
        m_entries.push_front( entry );
        while( static_cast<int>( m_entries.size() ) > m_capacity )
        {
            m_entries.pop_back();
        }
    }

    bool contains( const LookAssistAnalysisCacheKey &key ) const
    {
        if( !key.receiptIdentity ) return false;
        for( const auto &entry : m_entries )
        {
            if( entry.key == key ) return true;
        }
        return false;
    }

    bool lookup( const LookAssistAnalysisCacheKey &key, LookAssistAnalysisCacheEntry *out )
    {
        if( !key.receiptIdentity ) return false;
        for( auto it = m_entries.begin(); it != m_entries.end(); ++it )
        {
            if( it->key == key )
            {
                if( it != m_entries.begin() )
                {
                    m_entries.splice( m_entries.begin(), m_entries, it );
                }
                if( out ) *out = *it;
                return true;
            }
        }
        return false;
    }

    bool updateKeyframes( const void *receiptIdentity, const QString &keyframesSerialized )
    {
        if( !receiptIdentity ) return false;
        for( auto &entry : m_entries )
        {
            if( entry.key.receiptIdentity == receiptIdentity )
            {
                entry.keyframesSerialized = keyframesSerialized;
                return true;
            }
        }
        return false;
    }

    void invalidateReceipt( const void *receiptIdentity )
    {
        if( !receiptIdentity ) return;
        for( auto it = m_entries.begin(); it != m_entries.end(); )
        {
            if( it->key.receiptIdentity == receiptIdentity )
                it = m_entries.erase( it );
            else
                ++it;
        }
    }

private:
    int m_capacity = kDefaultCapacity;
    std::list<LookAssistAnalysisCacheEntry> m_entries;
};

} // namespace lookassist

#endif // LOOK_ASSIST_ANALYSIS_CACHE_H
