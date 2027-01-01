#ifndef EXPORTBATCHOUTCOME_H
#define EXPORTBATCHOUTCOME_H

// How a batch of export jobs ended. One job that failed makes the whole batch incomplete, whatever the jobs after it do, and only the
// start of the next batch takes that back. An incomplete batch runs no export script and is not reported as ready.
class ExportBatchOutcome
{
public:
    enum class End { Ready, Incomplete, Aborted };

    void beginBatch() { m_failed = false; }
    void jobFailed() { m_failed = true; }

    // A batch that the user ended is reported as that, also when a job had failed.
    End end( bool aborted ) const
    {
        if( aborted ) return End::Aborted;
        return m_failed ? End::Incomplete : End::Ready;
    }

private:
    bool m_failed = false;
};

#endif // EXPORTBATCHOUTCOME_H
