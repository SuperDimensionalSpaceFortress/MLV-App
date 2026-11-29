#include "BatchCpuSampler.h"

#include <QFile>
#include <QString>
#include <QStringList>

#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#include <pdh.h>
#endif

BatchCpuSampler::BatchCpuSampler()
{
#ifdef Q_OS_WIN
    PDH_HQUERY query = nullptr;
    if( PdhOpenQueryW( nullptr, 0, &query ) == ERROR_SUCCESS )
    {
        PDH_HCOUNTER counter = nullptr;
        if( PdhAddEnglishCounterW( query, L"\\Processor Information(_Total)\\% Processor Performance", 0, &counter ) == ERROR_SUCCESS )
        {
            PdhCollectQueryData( query ); /* rate counters need a first collection */
            m_query = query;
            m_counter = counter;
        }
        else
        {
            PdhCloseQuery( query );
        }
    }
#endif
}

BatchCpuSampler::~BatchCpuSampler()
{
#ifdef Q_OS_WIN
    if( m_query ) PdhCloseQuery( static_cast<PDH_HQUERY>( m_query ) );
#endif
}

double BatchCpuSampler::utilization()
{
    quint64 idle = 0, total = 0;
#ifdef Q_OS_WIN
    FILETIME idleTime, kernelTime, userTime;
    if( !GetSystemTimes( &idleTime, &kernelTime, &userTime ) ) return -1.0;
    auto toU64 = []( const FILETIME &t ) { return ( static_cast<quint64>( t.dwHighDateTime ) << 32 ) | t.dwLowDateTime; };
    idle = toU64( idleTime );
    total = toU64( kernelTime ) + toU64( userTime ); /* kernel time includes idle time */
#else
    QFile stat( QStringLiteral("/proc/stat") );
    if( !stat.open( QIODevice::ReadOnly ) ) return -1.0;
    const QStringList fields = QString::fromLatin1( stat.readLine() ).simplified().split( QLatin1Char(' ') );
    if( fields.size() < 5 || fields.first() != QLatin1String("cpu") ) return -1.0;
    for( int i = 1; i < fields.size(); ++i ) total += fields.at( i ).toULongLong();
    idle = fields.at( 4 ).toULongLong() + ( fields.size() > 5 ? fields.at( 5 ).toULongLong() : 0 );
#endif
    const bool primed = m_primed;
    const quint64 dIdle = idle - m_idle;
    const quint64 dTotal = total - m_total;
    m_idle = idle;
    m_total = total;
    m_primed = true;
    if( !primed || dTotal == 0 ) return -1.0;
    return 100.0 * static_cast<double>( dTotal - std::min( dIdle, dTotal ) ) / static_cast<double>( dTotal );
}

double BatchCpuSampler::performance()
{
#ifdef Q_OS_WIN
    if( !m_query ) return -1.0;
    if( PdhCollectQueryData( static_cast<PDH_HQUERY>( m_query ) ) != ERROR_SUCCESS ) return -1.0;
    PDH_FMT_COUNTERVALUE value;
    if( PdhGetFormattedCounterValue( static_cast<PDH_HCOUNTER>( m_counter ), PDH_FMT_DOUBLE, nullptr, &value ) != ERROR_SUCCESS
        || value.CStatus != ERROR_SUCCESS )
        return -1.0;
    return value.doubleValue;
#else
    return -1.0;
#endif
}
