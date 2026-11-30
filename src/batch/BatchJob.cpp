#include "BatchJob.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

namespace batch_job {

static uint32_t nonNegative( const QJsonValue &value )
{
    const double d = value.toDouble( 0.0 );
    return d > 0.0 ? static_cast<uint32_t>( d ) : 0u;
}

bool fromJson( const QByteArray &json, BatchJob *job, QString *error )
{
    if( !job ) return false;
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( json, &parseError );
    if( parseError.error != QJsonParseError::NoError || !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("job file is not a JSON object (%1)").arg( parseError.errorString() );
        return false;
    }
    const QJsonObject o = doc.object();
    const QString schema = o.value( QStringLiteral("schema") ).toString();
    if( !schema.isEmpty() && schema != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported job schema '%1' (expected %2)").arg( schema, QLatin1String( kSchema ) );
        return false;
    }

    BatchJob j;
    j.id = o.value( QStringLiteral("id") ).toString();
    j.name = o.value( QStringLiteral("name") ).toString();
    j.receiptPath = o.value( QStringLiteral("receipt") ).toString();
    j.outputPath = o.value( QStringLiteral("output") ).toString();
    j.exportFormat = o.value( QStringLiteral("format") ).toString( QStringLiteral("cdng") );
    j.cdngCodec = o.value( QStringLiteral("cdngCodec") ).toString();
    const QJsonObject r = o.value( QStringLiteral("rendered") ).toObject();
    j.renderedCodec = r.value( QStringLiteral("codec") ).toString();
    j.renderedContainer = r.value( QStringLiteral("container") ).toString();
    j.renderedResizeWidth = r.value( QStringLiteral("resizeWidth") ).toInt( 0 );
    j.renderedResizeHeight = r.value( QStringLiteral("resizeHeight") ).toInt( 0 );
    j.renderedResizeHeightLocked = r.value( QStringLiteral("resizeHeightLocked") ).toBool( false );
    j.renderedFfmpeg = r.value( QStringLiteral("ffmpeg") ).toString();
    j.cutIn = nonNegative( o.value( QStringLiteral("cutIn") ) );
    j.cutOut = nonNegative( o.value( QStringLiteral("cutOut") ) );
    j.namingRule = o.value( QStringLiteral("naming") ).toString( QStringLiteral("{clip}") );
    if( j.namingRule.trimmed().isEmpty() ) j.namingRule = QStringLiteral("{clip}");
    j.skipErrors = o.value( QStringLiteral("skipErrors") ).toBool( false );
    j.resume = o.value( QStringLiteral("resume") ).toBool( false );
    j.maxFrames = nonNegative( o.value( QStringLiteral("maxFrames") ) );
    j.lookSidecar = o.value( QStringLiteral("lookSidecar") ).toBool( false );

    const QJsonArray clips = o.value( QStringLiteral("clips") ).toArray();
    for( const QJsonValue &v : clips )
    {
        BatchJobClip c;
        if( v.isString() )
        {
            c.path = v.toString();
        }
        else
        {
            const QJsonObject co = v.toObject();
            c.path = co.value( QStringLiteral("path") ).toString();
            c.receiptPath = co.value( QStringLiteral("receipt") ).toString();
            c.outputName = co.value( QStringLiteral("outputName") ).toString();
        }
        if( c.path.trimmed().isEmpty() )
        {
            if( error ) *error = QStringLiteral("job clip %1 has no path").arg( j.clips.size() + 1 );
            return false;
        }
        j.clips.append( c );
    }
    if( j.clips.isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no clips");
        return false;
    }
    if( j.outputPath.trimmed().isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no output directory");
        return false;
    }
    j.loaded = true;
    *job = j;
    return true;
}

bool loadFile( const QString &path, BatchJob *job, QString *error )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = QStringLiteral("cannot read job file: %1").arg( path );
        return false;
    }
    return fromJson( f.readAll(), job, error );
}

QJsonObject toJsonObject( const BatchJob &job )
{
    QJsonObject o;
    o.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    o.insert( QStringLiteral("id"), job.id );
    o.insert( QStringLiteral("name"), job.name );
    QJsonArray clips;
    for( const BatchJobClip &c : job.clips )
    {
        QJsonObject co;
        co.insert( QStringLiteral("path"), c.path );
        if( !c.receiptPath.isEmpty() ) co.insert( QStringLiteral("receipt"), c.receiptPath );
        if( !c.outputName.isEmpty() ) co.insert( QStringLiteral("outputName"), c.outputName );
        clips.append( co );
    }
    o.insert( QStringLiteral("clips"), clips );
    o.insert( QStringLiteral("receipt"), job.receiptPath );
    o.insert( QStringLiteral("output"), job.outputPath );
    o.insert( QStringLiteral("format"), job.exportFormat );
    if( !job.cdngCodec.isEmpty() ) o.insert( QStringLiteral("cdngCodec"), job.cdngCodec );
    QJsonObject r;
    if( !job.renderedCodec.isEmpty() ) r.insert( QStringLiteral("codec"), job.renderedCodec );
    if( !job.renderedContainer.isEmpty() ) r.insert( QStringLiteral("container"), job.renderedContainer );
    if( job.renderedResizeWidth > 0 ) r.insert( QStringLiteral("resizeWidth"), job.renderedResizeWidth );
    if( job.renderedResizeHeight > 0 ) r.insert( QStringLiteral("resizeHeight"), job.renderedResizeHeight );
    if( job.renderedResizeHeightLocked ) r.insert( QStringLiteral("resizeHeightLocked"), true );
    if( !job.renderedFfmpeg.isEmpty() ) r.insert( QStringLiteral("ffmpeg"), job.renderedFfmpeg );
    if( !r.isEmpty() ) o.insert( QStringLiteral("rendered"), r );
    o.insert( QStringLiteral("cutIn"), static_cast<double>( job.cutIn ) );
    o.insert( QStringLiteral("cutOut"), static_cast<double>( job.cutOut ) );
    o.insert( QStringLiteral("naming"), job.namingRule );
    o.insert( QStringLiteral("skipErrors"), job.skipErrors );
    o.insert( QStringLiteral("resume"), job.resume );
    o.insert( QStringLiteral("maxFrames"), static_cast<double>( job.maxFrames ) );
    if( job.lookSidecar ) o.insert( QStringLiteral("lookSidecar"), true );
    return o;
}

QByteArray toJson( const BatchJob &job )
{
    return QJsonDocument( toJsonObject( job ) ).toJson( QJsonDocument::Indented );
}

QString expandNamingRule( const QString &rule, const QString &clipBaseName, int index1, const QString &jobName )
{
    QString out = rule;
    out.replace( QStringLiteral("{clip}"), clipBaseName );
    out.replace( QStringLiteral("{job}"), jobName );
    static const QRegularExpression padded( QStringLiteral("\\{index:(\\d{1,2})\\}") );
    QRegularExpressionMatch m = padded.match( out );
    while( m.hasMatch() )
    {
        const int width = m.captured( 1 ).toInt();
        out.replace( m.capturedStart(), m.capturedLength(),
                     QStringLiteral("%1").arg( index1, width, 10, QLatin1Char('0') ) );
        m = padded.match( out );
    }
    out.replace( QStringLiteral("{index}"), QString::number( index1 ) );
    return out;
}

QString outputNameFor( const BatchJob &job, int index, QString *error )
{
    if( index < 0 || index >= job.clips.size() )
    {
        if( error ) *error = QStringLiteral("clip index out of range");
        return QString();
    }
    const BatchJobClip &clip = job.clips.at( index );
    QString name = clip.outputName.trimmed();
    if( name.isEmpty() )
    {
        name = expandNamingRule( job.namingRule, QFileInfo( clip.path ).completeBaseName(), index + 1, job.name ).trimmed();
    }
    if( name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")
     || name.contains( QLatin1Char('/') ) || name.contains( QLatin1Char('\\') ) || name.contains( QLatin1Char(':') ) )
    {
        if( error ) *error = QStringLiteral("output name '%1' for clip %2 is empty or leaves the destination folder").arg( name ).arg( index + 1 );
        return QString();
    }
    return name;
}

QStringList toBatchArguments( const BatchJob &job )
{
    QStringList a;
    a << QStringLiteral("--input") << job.clips.first().path
      << QStringLiteral("--output") << job.outputPath
      << QStringLiteral("--export-format") << job.exportFormat;
    if( !job.receiptPath.isEmpty() ) a << QStringLiteral("--receipt") << job.receiptPath;
    if( !job.cdngCodec.isEmpty() ) a << QStringLiteral("--cdng-codec") << job.cdngCodec;
    if( !job.renderedCodec.isEmpty() ) a << QStringLiteral("--rendered-codec") << job.renderedCodec;
    if( !job.renderedContainer.isEmpty() ) a << QStringLiteral("--rendered-container") << job.renderedContainer;
    if( job.renderedResizeWidth > 0 ) a << QStringLiteral("--rendered-resize-width") << QString::number( job.renderedResizeWidth );
    if( job.renderedResizeHeight > 0 ) a << QStringLiteral("--rendered-resize-height") << QString::number( job.renderedResizeHeight );
    if( job.renderedResizeHeightLocked ) a << QStringLiteral("--rendered-resize-height-locked");
    if( !job.renderedFfmpeg.isEmpty() ) a << QStringLiteral("--rendered-ffmpeg") << job.renderedFfmpeg;
    if( job.skipErrors ) a << QStringLiteral("--skip-errors");
    if( job.resume ) a << QStringLiteral("--resume");
    if( job.maxFrames > 0 ) a << QStringLiteral("--max-frames") << QString::number( job.maxFrames );
    if( job.lookSidecar ) a << QStringLiteral("--look-sidecar");
    return a;
}

} // namespace batch_job
