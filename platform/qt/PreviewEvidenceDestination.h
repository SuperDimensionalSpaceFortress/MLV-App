#ifndef PREVIEW_EVIDENCE_DESTINATION_H
#define PREVIEW_EVIDENCE_DESTINATION_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r18 (adversary 57fe0914 A4): where the evidence file may not be created. Standard
// C++ only, so tests/console/preview_evidence_destination_oracle.cpp drives it against an exact oracle. Every argument
// is a KEY made by MainWindow::openPreviewEvidenceSession: the path where it really resolves, '/'-separated, lowercased
// on Windows. An empty key is an option the run did not set, and it is skipped.
//
// The rule before r18 refused only a file equal to another file of the run and a file at or below an output directory.
// Two more destinations change the run's own outputs or inputs:
//  - a FOLDER ON THE WAY to another path of the run: the evidence writer creates it as a file, so an output directory
//    or file below it can no longer be made (evidence C:/scratch/new, contact sheets in C:/scratch/new/stills);
//  - a LOADER PART NAME of a clip input: src/mlv/video_mlv.c opens the input's name with its last two characters
//    replaced by 00, 01, ... as further parts of the same clip, so a reservation there joins the input set.

#include <cstddef>
#include <string>
#include <vector>

namespace preview_evidence
{

enum class DestinationVerdict
{
    Admitted,
    SameFile,          // equal to another file of the run (files[index])
    InsideOutputDir,   // at or below an output directory (dirs[index])
    AncestorOfFile,    // a folder on the way to another file of the run (files[index])
    AncestorOfDir,     // a folder on the way to an output directory (dirs[index])
    InputPartName      // a name the loader opens as a part of a clip input (inputs[index])
};

struct DestinationCheck
{
    DestinationVerdict verdict = DestinationVerdict::Admitted;
    int index = -1;
};

// true when inner is outer itself or lies below it; a root key that already ends in '/' (c:/) is its own separator
inline bool destinationKeyAtOrUnder( const std::string &inner, const std::string &outer )
{
    if( outer.empty() || inner.size() < outer.size() || inner.compare( 0, outer.size(), outer ) != 0 ) return false;
    return inner.size() == outer.size() || outer.back() == '/' || inner[outer.size()] == '/';
}

// the loader's part naming (video_mlv.c: sprintf(seq_name, "%02d", seq_number); strcpy(&filename[strlen(filename) - 2],
// seq_name);): the input's key with its last two characters replaced by two ASCII digits. Every two-digit name is
// refused, whether or not the loader would reach it, so the verdict does not depend on which parts exist.
inline bool destinationIsPartName( const std::string &evidence, const std::string &input )
{
    if( input.size() < 2 || evidence.size() != input.size() ) return false;
    const std::size_t stem = input.size() - 2;
    if( evidence.compare( 0, stem, input, 0, stem ) != 0 ) return false;
    auto digit = []( char c ) { return c >= '0' && c <= '9'; };
    return digit( evidence[stem] ) && digit( evidence[stem + 1] );
}

// files: every other file the run reads or writes; dirs: the output directories it creates; inputs: the clip inputs
// the loader opens. The first refusal found is returned, in the order of the verdicts above.
inline DestinationCheck destinationRefusal( const std::string &evidence, const std::vector<std::string> &files,
                                            const std::vector<std::string> &dirs, const std::vector<std::string> &inputs )
{
    auto refuse = []( DestinationVerdict verdict, std::size_t index ) {
        DestinationCheck check;
        check.verdict = verdict;
        check.index = static_cast<int>( index );
        return check;
    };
    for( std::size_t i = 0; i < files.size(); ++i )
        if( !files[i].empty() && files[i] == evidence ) return refuse( DestinationVerdict::SameFile, i );
    for( std::size_t i = 0; i < dirs.size(); ++i )
        if( !dirs[i].empty() && destinationKeyAtOrUnder( evidence, dirs[i] ) )
            return refuse( DestinationVerdict::InsideOutputDir, i );
    for( std::size_t i = 0; i < files.size(); ++i )
        if( !files[i].empty() && destinationKeyAtOrUnder( files[i], evidence ) )
            return refuse( DestinationVerdict::AncestorOfFile, i );
    for( std::size_t i = 0; i < dirs.size(); ++i )
        if( !dirs[i].empty() && destinationKeyAtOrUnder( dirs[i], evidence ) )
            return refuse( DestinationVerdict::AncestorOfDir, i );
    for( std::size_t i = 0; i < inputs.size(); ++i )
        if( !inputs[i].empty() && destinationIsPartName( evidence, inputs[i] ) )
            return refuse( DestinationVerdict::InputPartName, i );
    return DestinationCheck();
}

} // namespace preview_evidence

#endif // PREVIEW_EVIDENCE_DESTINATION_H
