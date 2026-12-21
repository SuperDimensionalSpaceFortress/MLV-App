// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r18 (adversary 57fe0914 A4): runs preview_evidence::destinationRefusal (the rule
// MainWindow::openPreviewEvidenceSession applies before anything is reserved) over the cases on stdin.
// tools/repo_hygiene/test_preview_presentation_runtime.py generates the cases and compares every verdict with its own
// exact oracle.
//
// One case per input line: "<evidence>\t<files>\t<dirs>\t<inputs>", each list joined by '|' (an empty field is an
// empty list; an empty entry is an option the run did not set). One answer per case: "VERDICT <name> <index>", then
// "CASES <n>". --old judges each case by the rule before r18: equal to a file, or at or below an output directory.
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "../../platform/qt/PreviewEvidenceDestination.h"

static std::vector<std::string> splitList( const std::string &field )
{
    std::vector<std::string> parts;
    if( field.empty() ) return parts;
    std::size_t start = 0;
    for( ;; )
    {
        const std::size_t at = field.find( '|', start );
        parts.push_back( field.substr( start, at == std::string::npos ? std::string::npos : at - start ) );
        if( at == std::string::npos ) break;
        start = at + 1;
    }
    return parts;
}

static const char *verdictName( preview_evidence::DestinationVerdict verdict )
{
    switch( verdict )
    {
    case preview_evidence::DestinationVerdict::Admitted: return "ADMITTED";
    case preview_evidence::DestinationVerdict::SameFile: return "SAME_FILE";
    case preview_evidence::DestinationVerdict::InsideOutputDir: return "INSIDE_OUTPUT_DIR";
    case preview_evidence::DestinationVerdict::AncestorOfFile: return "ANCESTOR_OF_FILE";
    case preview_evidence::DestinationVerdict::AncestorOfDir: return "ANCESTOR_OF_DIR";
    case preview_evidence::DestinationVerdict::InputPartName: return "INPUT_PART_NAME";
    }
    return "UNKNOWN";
}

// the rule as 2851cb35 shipped it: only equality with a file, and the evidence at or below an output directory
static preview_evidence::DestinationCheck oldRule( const std::string &evidence, const std::vector<std::string> &files,
                                                   const std::vector<std::string> &dirs )
{
    preview_evidence::DestinationCheck check;
    for( std::size_t i = 0; i < files.size(); ++i )
    {
        if( !files[i].empty() && files[i] == evidence )
        {
            check.verdict = preview_evidence::DestinationVerdict::SameFile;
            check.index = static_cast<int>( i );
            return check;
        }
    }
    for( std::size_t i = 0; i < dirs.size(); ++i )
    {
        if( !dirs[i].empty() && ( evidence + '/' ).compare( 0, dirs[i].size() + 1, dirs[i] + '/' ) == 0 )
        {
            check.verdict = preview_evidence::DestinationVerdict::InsideOutputDir;
            check.index = static_cast<int>( i );
            return check;
        }
    }
    return check;
}

// r18 pass 1 (adversary bbb82791 A2/A3): a fake file system, "path=real|path=real"; a path exists iff it is listed
static std::map<std::string, std::string> parseFs( const std::string &field )
{
    std::map<std::string, std::string> fs;
    for( const std::string &pair : splitList( field ) )
    {
        const std::size_t eq = pair.find( '=' );
        if( eq != std::string::npos ) fs[pair.substr( 0, eq )] = pair.substr( eq + 1 );
    }
    return fs;
}

// the keys as bbb82791 made them: the path itself if it exists, else its parent resolved plus its name, else as written
static std::string oldKey( const std::string &absolute, const std::map<std::string, std::string> &fs )
{
    const auto self = fs.find( absolute );
    if( self != fs.end() ) return self->second;
    const std::size_t slash = absolute.find_last_of( '/' );
    if( slash == std::string::npos ) return absolute;
    std::string folder = absolute.substr( 0, slash );
    if( folder.empty() || folder.back() == ':' ) folder += '/';
    const auto parent = fs.find( folder );
    if( parent == fs.end() ) return absolute;
    return parent->second.back() == '/' ? parent->second + absolute.substr( slash + 1 ) : parent->second + absolute.substr( slash );
}

static std::vector<std::string> splitTabs( const std::string &line )
{
    std::vector<std::string> fields;
    std::size_t start = 0;
    for( ;; )
    {
        const std::size_t at = line.find( '\t', start );
        fields.push_back( line.substr( start, at == std::string::npos ? std::string::npos : at - start ) );
        if( at == std::string::npos ) break;
        start = at + 1;
    }
    return fields;
}

static int runFsModes( const std::string &mode )
{
    std::string line;
    long cases = 0;
    while( std::getline( std::cin, line ) )
    {
        if( !line.empty() && line.back() == '\r' ) line.pop_back();
        if( line.empty() ) continue;
        const std::vector<std::string> fields = splitTabs( line );
        if( mode == "--mapp" )
        {
            std::cout << "MAPP " << preview_evidence::destinationMappSidecar( fields[0] ) << "\n";
            ++cases;
            continue;
        }
        if( mode == "--fold" )   // r20 (806ed385 A4): the Win32 fold of each line, between brackets (spaces stay visible)
        {
            std::cout << "FOLD [" << preview_evidence::destinationWin32Fold( fields[0] ) << "]\n";
            ++cases;
            continue;
        }
        const std::size_t need = mode == "--resolve" ? 2 : 5;
        if( fields.size() != need )
        {
            std::cout << "BAD_CASE fields=" << fields.size() << "\n";
            return 2;
        }
        const std::map<std::string, std::string> fs = parseFs( fields[need - 1] );
        auto canonicalOf = [&fs]( const std::string &path ) {
            const auto it = fs.find( path );
            return it == fs.end() ? std::string() : it->second;
        };
        if( mode == "--resolve" )
        {
            std::cout << "RESOLVED " << preview_evidence::destinationResolvedPath( fields[0], canonicalOf ) << "\t"
                      << preview_evidence::destinationLoaderPath( fields[0], canonicalOf ) << "\n";
            ++cases;
            continue;
        }
        const bool old = mode == "--old-keys";
        auto keyed = [&]( const std::string &field, bool loader ) {
            std::vector<std::string> out;
            for( const std::string &path : splitList( field ) )
            {
                if( path.empty() ) out.push_back( std::string() );
                else if( old ) out.push_back( oldKey( path, fs ) );
                else out.push_back( loader ? preview_evidence::destinationLoaderPath( path, canonicalOf )
                                           : preview_evidence::destinationResolvedPath( path, canonicalOf ) );
            }
            return out;
        };
        const std::string evidence = old ? oldKey( fields[0], fs )
                                         : preview_evidence::destinationResolvedPath( fields[0], canonicalOf );
        const preview_evidence::DestinationCheck check = preview_evidence::destinationRefusal(
            evidence, keyed( fields[1], false ), keyed( fields[2], false ), keyed( fields[3], true ) );
        std::cout << "VERDICT " << verdictName( check.verdict ) << " " << check.index << "\n";
        ++cases;
    }
    std::cout << "CASES " << cases << "\n";
    return 0;
}

int main( int argc, char **argv )
{
    if( argc > 1 && ( std::strcmp( argv[1], "--resolve" ) == 0 || std::strcmp( argv[1], "--case-fs" ) == 0
                      || std::strcmp( argv[1], "--old-keys" ) == 0 || std::strcmp( argv[1], "--mapp" ) == 0
                      || std::strcmp( argv[1], "--fold" ) == 0 ) )
        return runFsModes( argv[1] );
    const bool old = argc > 1 && std::strcmp( argv[1], "--old" ) == 0;
    std::string line;
    long cases = 0;
    while( std::getline( std::cin, line ) )
    {
        if( !line.empty() && line.back() == '\r' ) line.pop_back();
        if( line.empty() ) continue;
        std::vector<std::string> fields;
        std::size_t start = 0;
        for( ;; )
        {
            const std::size_t at = line.find( '\t', start );
            fields.push_back( line.substr( start, at == std::string::npos ? std::string::npos : at - start ) );
            if( at == std::string::npos ) break;
            start = at + 1;
        }
        if( fields.size() != 4 )
        {
            std::cout << "BAD_CASE fields=" << fields.size() << "\n";
            return 2;
        }
        const std::vector<std::string> files = splitList( fields[1] );
        const std::vector<std::string> dirs = splitList( fields[2] );
        const std::vector<std::string> inputs = splitList( fields[3] );
        const preview_evidence::DestinationCheck check =
            old ? oldRule( fields[0], files, dirs ) : preview_evidence::destinationRefusal( fields[0], files, dirs, inputs );
        std::cout << "VERDICT " << verdictName( check.verdict ) << " " << check.index << "\n";
        ++cases;
    }
    std::cout << "CASES " << cases << "\n";
    return 0;
}
