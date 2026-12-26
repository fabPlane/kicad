/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <memory>
#include <vector>

#include <boost/test/unit_test.hpp>

#include <wx/filename.h>

#include <qa_utils/wx_utils/unit_test_utils.h>
#include <pcbnew_utils/board_test_utils.h>

#include <board.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_text.h>
#include <connectivity/connectivity_data.h>
#include <drc/drc_exclusion.h>
#include <drc/drc_item.h>
#include <footprint.h>
#include <geometry/shape_compound.h>
#include <geometry/shape_line_chain.h>
#include <geometry/shape_segment.h>
#include <pcb_barcode.h>
#include <pcb_dimension.h>
#include <pcb_table.h>
#include <pcb_tablecell.h>
#include <pcb_text.h>
#include <pcb_textbox.h>
#include <pcb_track.h>
#include <board_design_settings.h>
#include <board_stackup_manager/board_stackup.h>
#include <connectivity/connectivity_data.h>
#include <lset.h>
#include <drc/drc_exclusion.h>
#include <drc/drc_rule.h>
#include <pcb_marker.h>
#include <settings/settings_manager.h>
#include <zone.h>
#include <zone_filler.h>

#include <api/api_enums.h>
#include <api/api_handler_common.h>
#include <api/api_utils.h>
#include <api/api_handler_pcb.h>
#include <api/api_task_scheduler.h>
#include <api/headless_pcb_context.h>
#include <api/board/board.pb.h>
#include <api/board/board_commands.pb.h>
#include <api/board/board_rules.pb.h>
#include <api/board/board_tasks.pb.h>
#include <api/common/capabilities.pb.h>
#include <api/internal/cross_probe_commands.pb.h>
#include <api/common/commands/editor_commands.pb.h>
#include <api/common/envelope.pb.h>
#include <api/common/tasks.pb.h>
#include <api/common/types/base_types.pb.h>
#include <jobs/job_export_pcb_odb.h>


namespace
{

/// issue5830 is a four-copper-zone board with stable, human-readable zone UUIDs.
const wxString F_CU_ZONE   = wxS( "00000000-0000-0000-0000-00005c07d704" );
const wxString B_CU_ZONE   = wxS( "00000000-0000-0000-0000-00005c07d701" );
const wxString IN1_CU_ZONE = wxS( "00000000-0000-0000-0000-00005c07d707" );
const wxString IN2_CU_ZONE = wxS( "00000000-0000-0000-0000-00005c07d70a" );


struct API_HANDLER_PCB_FIXTURE
{
    SETTINGS_MANAGER                      m_settingsManager;
    std::unique_ptr<BOARD>                m_board;
    std::shared_ptr<HEADLESS_PCB_CONTEXT> m_context;

    // The context takes ownership of the board; the returned raw pointer lets the test inspect
    // zone state after the handler runs.
    BOARD* loadBoard( const wxString& aRelPath )
    {
        KI_TEST::LoadBoard( m_settingsManager, aRelPath, m_board );

        BOARD* board = m_board.get();
        m_context = std::make_shared<HEADLESS_PCB_CONTEXT>( std::move( m_board ),
                                                            &m_settingsManager.Prj(), nullptr );
        return board;
    }

    kiapi::common::ApiRequest makeRefillRequest( BOARD* aBoard, const std::vector<wxString>& aZoneIds ) const
    {
        kiapi::board::commands::RefillZones command;
        command.mutable_board()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
        command.mutable_board()->set_board_filename(
                wxFileName( aBoard->GetFileName() ).GetFullName().ToStdString() );

        for( const wxString& id : aZoneIds )
            command.add_zones()->set_value( id.ToStdString() );

        kiapi::common::ApiRequest request;
        request.mutable_header()->set_client_name( "kicad.qa" );
        BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

        return request;
    }

    ZONE* zoneByUuid( BOARD* aBoard, const wxString& aUuid ) const
    {
        for( ZONE* zone : aBoard->Zones() )
        {
            if( zone->m_Uuid.AsString() == aUuid )
                return zone;
        }

        return nullptr;
    }

    void unfillAll( BOARD* aBoard ) const
    {
        // Start from a clean slate so a positive IsFilled() result can only come from this fill
        for( ZONE* zone : aBoard->Zones() )
        {
            zone->UnFill();
            BOOST_REQUIRE( !zone->IsFilled() );
        }
    }
};


kiapi::common::ApiRequest makeBeginCommitRequest()
{
    // No header, so the pre-11.0 path assumes the PCB editor
    kiapi::common::commands::BeginCommit command;

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    return request;
}


template <typename T>
kiapi::common::ApiRequest makeRequest( const T& aCommand )
{
    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    request.mutable_message()->PackFrom( aCommand );

    return request;
}


kiapi::common::types::DocumentSpecifier pcbDocument( BOARD* aBoard )
{
    kiapi::common::types::DocumentSpecifier document;
    document.set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    document.set_board_filename( wxFileName( aBoard->GetFileName() ).GetFullName().ToStdString() );

    return document;
}


kiapi::board::BoardStackupLayer* addStackupLayer( kiapi::board::BoardStackup& aStackup,
                                                  kiapi::board::BoardStackupLayerType aType,
                                                  kiapi::board::types::BoardLayer aLayer, int aThicknessNm )
{
    kiapi::board::BoardStackupLayer* layer = aStackup.add_layers();
    layer->set_type( aType );
    layer->set_layer( aLayer );
    layer->set_enabled( true );
    layer->mutable_thickness()->set_value_nm( aThicknessNm );

    if( aType == kiapi::board::BoardStackupLayerType::BSLT_DIELECTRIC )
    {
        kiapi::board::BoardStackupDielectricProperties* props = layer->mutable_dielectric()->add_layer();
        props->set_epsilon_r( 4.5 );
        props->set_loss_tangent( 0.02 );
        props->set_material_name( "FR4" );
        props->mutable_thickness()->set_value_nm( aThicknessNm );
        layer->mutable_dielectric()->set_type( kiapi::board::BoardStackupDielectricType::BSDT_CORE );
    }

    return layer;
}


/// A minimal, valid physical stackup with the given number of copper layers
kiapi::board::BoardStackup makeCopperStackup( int aCopperLayers )
{
    using namespace kiapi::board;
    using kiapi::board::types::BoardLayer;

    BoardStackup stackup;
    stackup.mutable_finish()->set_type_name( "ENIG" );

    addStackupLayer( stackup, BSLT_SILKSCREEN, BoardLayer::BL_F_SilkS, 0 );
    addStackupLayer( stackup, BSLT_SOLDERMASK, BoardLayer::BL_F_Mask, 10000 );

    LSEQ copper = LSET::AllCuMask( aCopperLayers ).CuStack();

    for( size_t i = 0; i < copper.size(); ++i )
    {
        if( i > 0 )
            addStackupLayer( stackup, BSLT_DIELECTRIC, BoardLayer::BL_UNKNOWN, 200000 );

        addStackupLayer( stackup, BSLT_COPPER, ToProtoEnum<PCB_LAYER_ID, BoardLayer>( copper[i] ), 35000 );
    }

    addStackupLayer( stackup, BSLT_SOLDERMASK, BoardLayer::BL_B_Mask, 10000 );
    addStackupLayer( stackup, BSLT_SILKSCREEN, BoardLayer::BL_B_SilkS, 0 );

    return stackup;
}


kiapi::common::ApiRequest makeRevertRequest( BOARD* aBoard )
{
    kiapi::common::commands::RevertDocument command;
    command.mutable_document()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    command.mutable_document()->set_board_filename( wxFileName( aBoard->GetFileName() ).GetFullName().ToStdString() );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    return request;
}


kiapi::common::types::DocumentSpecifier makeBoardDocument( const BOARD& aBoard )
{
    kiapi::common::types::DocumentSpecifier document;
    document.set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    document.set_board_filename( wxFileName( aBoard.GetFileName() ).GetFullName().ToStdString() );

    return document;
}


kiapi::common::ApiRequest makeStartRefillZonesTaskRequest(
        const BOARD& aBoard, const std::vector<wxString>& aZoneIds = {} )
{
    kiapi::board::tasks::StartRefillZonesTask command;
    *command.mutable_board() = makeBoardDocument( aBoard );

    for( const wxString& id : aZoneIds )
        command.add_zones()->set_value( id.ToStdString() );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    return request;
}


kiapi::common::ApiRequest makeStartDrcTaskRequest( const BOARD& aBoard, bool aTestSchematicParity = false,
                                                   bool aRequireZonesFilled = false )
{
    kiapi::board::tasks::StartDrcTask command;
    *command.mutable_board() = makeBoardDocument( aBoard );
    command.set_test_schematic_parity( aTestSchematicParity );
    command.set_require_zones_filled( aRequireZonesFilled );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    return request;
}


kiapi::common::ApiRequest makeGetDrcTaskResultRequest( const std::string& aToken )
{
    kiapi::board::tasks::GetDrcTaskResult command;
    command.mutable_token()->set_value( aToken );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    return request;
}

} // namespace


BOOST_FIXTURE_TEST_SUITE( ApiHandlerPcb, API_HANDLER_PCB_FIXTURE )


BOOST_AUTO_TEST_CASE( OdbJobRequestMapsVariants )
{
    using PACKAGING = JOB_EXPORT_PCB_ODB::VARIANT_PACKAGING;
    kiapi::board::jobs::RunBoardJobExportODB request;
    request.add_variant_names( "var1" );
    request.add_variant_names( "var2" );
    request.set_variant( "legacy" );
    request.set_variant_packaging( kiapi::board::jobs::ODBVP_COMBINED );
    request.set_manufacturer_part_number_column( "MPN" );
    JOB_EXPORT_PCB_ODB job;
    ApplyOdbJobRequest( request, job );
    BOOST_REQUIRE_EQUAL( job.m_variantNames.size(), 2u );
    BOOST_CHECK_EQUAL( job.m_variantNames[0], wxS( "var1" ) );
    BOOST_CHECK_EQUAL( job.m_variantNames[1], wxS( "var2" ) );
    BOOST_CHECK( job.m_variantPackaging == PACKAGING::COMBINED );
    BOOST_CHECK_EQUAL( job.m_colMfgPn, wxString( wxS( "MPN" ) ) );

    kiapi::board::jobs::RunBoardJobExportODB legacyRequest;
    legacyRequest.set_variant( "legacy" );
    JOB_EXPORT_PCB_ODB legacyJob;
    ApplyOdbJobRequest( legacyRequest, legacyJob );
    BOOST_REQUIRE_EQUAL( legacyJob.m_variantNames.size(), 1u );
    BOOST_CHECK_EQUAL( legacyJob.m_variantNames[0], wxS( "legacy" ) );
    BOOST_CHECK( legacyJob.m_variantPackaging == PACKAGING::SEPARATE );
}


BOOST_AUTO_TEST_CASE( OdbJobRequestMapsExportOptions )
{
    kiapi::board::jobs::RunBoardJobExportODB request;
    request.set_origin( kiapi::board::jobs::ODBO_GRID );
    request.set_product_name( "board product" );
    request.mutable_content()->set_data_set( kiapi::board::jobs::FDS_ASSEMBLY );
    request.mutable_content()->set_sections( "KP" );
    request.mutable_content()->set_net_names( kiapi::board::jobs::FNNP_ANONYMIZE );

    JOB_EXPORT_PCB_ODB job;
    ApplyOdbJobRequest( request, job );
    BOOST_CHECK( job.m_origin == JOB_EXPORT_PCB_ODB::ORIGIN::GRID );
    BOOST_CHECK_EQUAL( job.m_productName, wxString( wxS( "board product" ) ) );
    BOOST_CHECK( job.m_dataSet == JOB_EXPORT_PCB_FAB::DATA_SET::ASSEMBLY );
    BOOST_REQUIRE( job.m_sections );
    BOOST_CHECK_EQUAL( *job.m_sections, wxString( wxS( "KP" ) ) );
    BOOST_CHECK( job.m_netNames == JOB_EXPORT_PCB_FAB::NET_NAMES::ANONYMIZE );

    kiapi::board::jobs::RunBoardJobExportODB legacy;
    JOB_EXPORT_PCB_ODB                       defaultJob;
    ApplyOdbJobRequest( legacy, defaultJob );
    BOOST_CHECK( defaultJob.m_origin == JOB_EXPORT_PCB_ODB::ORIGIN::ABSOLUTE_COORDS );
    BOOST_CHECK( defaultJob.m_dataSet == JOB_EXPORT_PCB_FAB::DATA_SET::USERDEF );
    BOOST_CHECK( defaultJob.m_netNames == JOB_EXPORT_PCB_FAB::NET_NAMES::INCLUDE );
}


BOOST_AUTO_TEST_CASE( RefillZonesSubset )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    API_HANDLER_PCB           handler( m_context );
    kiapi::common::ApiRequest request = makeRefillRequest( board, { F_CU_ZONE, IN1_CU_ZONE } );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "RefillZones returned status " << result.error().status() << ": "
                                                    << result.error().error_message() );
    }

    BOOST_CHECK_EQUAL( result->status().status(), kiapi::common::ApiStatusCode::AS_OK );

    ZONE* fCu   = zoneByUuid( board, F_CU_ZONE );
    ZONE* bCu   = zoneByUuid( board, B_CU_ZONE );
    ZONE* in1Cu = zoneByUuid( board, IN1_CU_ZONE );
    ZONE* in2Cu = zoneByUuid( board, IN2_CU_ZONE );

    BOOST_REQUIRE( fCu && bCu && in1Cu && in2Cu );

    // Exactly the requested zones must be filled; the others must be untouched.
    BOOST_CHECK( fCu->IsFilled() );
    BOOST_CHECK( in1Cu->IsFilled() );
    BOOST_CHECK( !bCu->IsFilled() );
    BOOST_CHECK( !in2Cu->IsFilled() );
}


BOOST_AUTO_TEST_CASE( RefillZonesSubsetRebuildsConnectivity )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    // Baseline ratsnest with every zone empty; the GND planes are unfilled so their pads still
    // ratsnest together.
    board->BuildConnectivity();
    const unsigned baseline = board->GetConnectivity()->GetUnconnectedCount( false );
    BOOST_REQUIRE_MESSAGE( baseline > 0, "expected an unconnected baseline with zones empty" );

    API_HANDLER_PCB           handler( m_context );
    kiapi::common::ApiRequest request = makeRefillRequest( board, { F_CU_ZONE, IN1_CU_ZONE } );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "RefillZones returned status " << result.error().status() << ": "
                                                    << result.error().error_message() );
    }

    const unsigned afterFill = board->GetConnectivity()->GetUnconnectedCount( false );

    // Filling the GND planes bridges GND pads that previously ratsnested, so the unconnected
    // count drops.  Push cleared the ratsnest, so if the handler skipped the connectivity
    // rebuild this would read zero instead of the reduced-but-nonzero count.
    BOOST_CHECK_MESSAGE( afterFill > 0, "connectivity was cleared, not rebuilt, after the fill" );
    BOOST_CHECK_MESSAGE( afterFill < baseline,
                         "filling the GND planes should reduce the unconnected count ("
                                 << afterFill << " vs baseline " << baseline << ")" );
}


BOOST_AUTO_TEST_CASE( RefillZonesAllHeadless )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    API_HANDLER_PCB           handler( m_context );
    kiapi::common::ApiRequest request = makeRefillRequest( board, {} );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "RefillZones returned status " << result.error().status() << ": "
                                                    << result.error().error_message() );
    }

    BOOST_CHECK_EQUAL( result->status().status(), kiapi::common::ApiStatusCode::AS_OK );

    // With no frame the empty-zones request must fill everything synchronously
    for( ZONE* zone : board->Zones() )
        BOOST_CHECK_MESSAGE( zone->IsFilled(), "zone " << zone->m_Uuid.AsStdString() << " not filled" );
}


BOOST_AUTO_TEST_CASE( RefillZonesUnknownIdRejected )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB           handler( m_context );
    kiapi::common::ApiRequest request =
            makeRefillRequest( board, { wxS( "deadbeef-0000-0000-0000-000000000000" ) } );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


// RevertDocument reloads the board, freeing every item an in-flight client commit points at.
// The handler must refuse with AS_BUSY while a commit is open, or the pointers dangle
// (use-after-free). Latent UAF found via #24803.
BOOST_AUTO_TEST_CASE( RevertDocumentRejectedWithOpenCommit )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    // Open a client transaction, as a client staging edits would
    kiapi::common::ApiRequest beginRequest = makeBeginCommitRequest();
    BOOST_REQUIRE( handler.Handle( beginRequest ).has_value() );

    kiapi::common::ApiRequest request = makeRevertRequest( board );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BUSY );
    BOOST_CHECK( result.error().error_message().find( "commit" ) != std::string::npos );
}


// With no open commit the guard passes; the reload then needs a running editor, so a headless
// handler reports AS_UNIMPLEMENTED. This confirms the guard does not reject the normal path.
BOOST_AUTO_TEST_CASE( RevertDocumentWithoutCommitPassesGuard )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB           handler( m_context );
    kiapi::common::ApiRequest request = makeRevertRequest( board );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


BOOST_AUTO_TEST_CASE( UpdateBoardStackupRoundTrip )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::commands::UpdateBoardStackup command;
    *command.mutable_board() = pcbDocument( board );
    *command.mutable_stackup() = makeCopperStackup( 4 );
    command.mutable_stackup()->mutable_impedance()->set_is_controlled( true );

    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "UpdateBoardStackup returned status " << result.error().status() << ": "
                                                           << result.error().error_message() );
    }

    kiapi::board::commands::BoardStackupResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );

    const BOARD_DESIGN_SETTINGS& bds = board->GetDesignSettings();
    const BOARD_STACKUP&         stackup = bds.GetStackupDescriptor();

    BOOST_CHECK( bds.m_HasStackup );
    BOOST_CHECK_EQUAL( board->GetCopperLayerCount(), 4 );
    BOOST_CHECK_EQUAL( stackup.m_FinishType, wxS( "ENIG" ) );
    BOOST_CHECK( stackup.m_HasDielectricConstrains );

    // 4 copper + 3 dielectric + 2 mask + 2 silk
    BOOST_CHECK_EQUAL( stackup.GetCount(), 11 );
    BOOST_CHECK_EQUAL( response.stackup().layers_size(), 11 );
    BOOST_CHECK_EQUAL( response.stackup().finish().type_name(), "ENIG" );

    // Board thickness follows the stackup: 4 * 35um + 3 * 200um + 2 * 10um
    BOOST_CHECK_EQUAL( bds.GetBoardThickness(), stackup.BuildBoardThicknessFromStackup() );
    BOOST_CHECK_EQUAL( bds.GetBoardThickness(), 4 * 35000 + 3 * 200000 + 2 * 10000 );

    // The response carries the user-visible layer names that Deserialize does not know about
    bool sawFCu = false;

    for( const kiapi::board::BoardStackupLayer& layer : response.stackup().layers() )
    {
        if( layer.layer() == kiapi::board::types::BoardLayer::BL_F_Cu )
        {
            sawFCu = true;
            BOOST_CHECK_EQUAL( layer.user_name(), board->GetLayerName( F_Cu ).ToStdString() );
        }
    }

    BOOST_CHECK( sawFCu );
}


BOOST_AUTO_TEST_CASE( UpdateBoardStackupRejectsMalformed )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    const int originalCount = board->GetCopperLayerCount();

    // Odd number of copper layers
    {
        kiapi::board::commands::UpdateBoardStackup command;
        *command.mutable_board() = pcbDocument( board );
        *command.mutable_stackup() = makeCopperStackup( 4 );
        addStackupLayer( *command.mutable_stackup(), kiapi::board::BSLT_COPPER,
                         kiapi::board::types::BoardLayer::BL_In3_Cu, 35000 );

        kiapi::common::ApiRequest request = makeRequest( command );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE( !result.has_value() );
        BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
    }

    // A copper entry that names a non-copper board layer
    {
        kiapi::board::commands::UpdateBoardStackup command;
        *command.mutable_board() = pcbDocument( board );
        addStackupLayer( *command.mutable_stackup(), kiapi::board::BSLT_COPPER,
                         kiapi::board::types::BoardLayer::BL_F_Mask, 35000 );
        addStackupLayer( *command.mutable_stackup(), kiapi::board::BSLT_COPPER,
                         kiapi::board::types::BoardLayer::BL_B_Cu, 35000 );

        kiapi::common::ApiRequest request = makeRequest( command );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE( !result.has_value() );
        BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
    }

    // Copper layers out of stack order
    {
        kiapi::board::commands::UpdateBoardStackup command;
        *command.mutable_board() = pcbDocument( board );
        addStackupLayer( *command.mutable_stackup(), kiapi::board::BSLT_COPPER,
                         kiapi::board::types::BoardLayer::BL_B_Cu, 35000 );
        addStackupLayer( *command.mutable_stackup(), kiapi::board::BSLT_COPPER,
                         kiapi::board::types::BoardLayer::BL_F_Cu, 35000 );

        kiapi::common::ApiRequest request = makeRequest( command );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE( !result.has_value() );
        BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
    }

    BOOST_CHECK_EQUAL( board->GetCopperLayerCount(), originalCount );
}


// Dropping copper layers from the stackup disables them and deletes their content, as the
// message documentation warns
BOOST_AUTO_TEST_CASE( UpdateBoardStackupRemovesLayers )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    BOOST_REQUIRE_EQUAL( board->GetCopperLayerCount(), 4 );
    BOOST_REQUIRE( zoneByUuid( board, IN1_CU_ZONE ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::commands::UpdateBoardStackup command;
    *command.mutable_board() = pcbDocument( board );
    *command.mutable_stackup() = makeCopperStackup( 2 );

    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "UpdateBoardStackup returned status " << result.error().status() << ": "
                                                           << result.error().error_message() );
    }

    BOOST_CHECK_EQUAL( board->GetCopperLayerCount(), 2 );
    BOOST_CHECK( !board->IsLayerEnabled( In1_Cu ) );
    BOOST_CHECK( !board->IsLayerEnabled( In2_Cu ) );
    BOOST_CHECK( board->IsLayerEnabled( F_Cu ) );
    BOOST_CHECK( board->IsLayerEnabled( Edge_Cuts ) );

    // Zones on the removed inner layers are gone; the outer ones survive
    BOOST_CHECK( !zoneByUuid( board, IN1_CU_ZONE ) );
    BOOST_CHECK( !zoneByUuid( board, IN2_CU_ZONE ) );
    BOOST_CHECK( zoneByUuid( board, F_CU_ZONE ) );
    BOOST_CHECK( zoneByUuid( board, B_CU_ZONE ) );
}


BOOST_AUTO_TEST_CASE( RefreshEditorHeadlessIsNoOp )
{
    loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::commands::RefreshEditor command;
    command.set_frame( kiapi::common::types::FT_PCB_EDITOR );

    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE( result.has_value() );
    BOOST_CHECK_EQUAL( result->status().status(), kiapi::common::ApiStatusCode::AS_OK );

    // A request for another editor is left for that editor's handler
    command.set_frame( kiapi::common::types::FT_SCHEMATIC_EDITOR );
    request = makeRequest( command );
    result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );
}


BOOST_AUTO_TEST_CASE( FocusOnItemHeadlessIsNoOp )
{
    loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::internal::FocusOnItem command;
    command.mutable_focus_item()->mutable_footprint()->set_reference( "R1" );

    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE( result.has_value() );
    BOOST_CHECK_EQUAL( result->status().status(), kiapi::common::ApiStatusCode::AS_OK );

    kiapi::internal::FocusOnItemResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_CHECK_EQUAL( response.status(), kiapi::internal::CPS_OK );

    // Sheet paths belong to the schematic handler
    command.mutable_focus_item()->mutable_sheet_path();
    request = makeRequest( command );
    result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );
}


BOOST_AUTO_TEST_CASE( SaveItemsToStringHeadless )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::commands::SaveItemsToString command;
    *command.mutable_header()->mutable_document() = pcbDocument( board );
    command.add_items()->set_value( F_CU_ZONE.ToStdString() );
    command.add_items()->set_value( B_CU_ZONE.ToStdString() );

    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    if( !result.has_value() )
    {
        BOOST_FAIL( "SaveItemsToString returned status " << result.error().status() << ": "
                                                          << result.error().error_message() );
    }

    kiapi::common::commands::SavedSelectionResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );

    BOOST_REQUIRE_EQUAL( response.ids_size(), 2 );
    BOOST_CHECK_EQUAL( response.ids( 0 ).value(), F_CU_ZONE.ToStdString() );
    BOOST_CHECK_EQUAL( response.ids( 1 ).value(), B_CU_ZONE.ToStdString() );

    // Same clipboard format as SaveSelectionToString: a board wrapper with the items inside
    BOOST_CHECK( response.contents().find( "(kicad_pcb" ) != std::string::npos );
    BOOST_CHECK( response.contents().find( "(zone" ) != std::string::npos );
    BOOST_CHECK( response.contents().find( "(footprint" ) == std::string::npos );

    // Unknown items are an error rather than silently skipped
    command.add_items()->set_value( "deadbeef-0000-0000-0000-000000000000" );
    request = makeRequest( command );
    result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );

    // A header for another document type is passed on to the other handlers
    command.mutable_header()->mutable_document()->set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
    request = makeRequest( command );
    result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );
}


BOOST_AUTO_TEST_CASE( GetDocumentRevisionTracksChanges )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::commands::GetDocumentRevision query;
    *query.mutable_document() = pcbDocument( board );

    auto revision = [&]() -> uint64_t
    {
        kiapi::common::ApiRequest request = makeRequest( query );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "GetDocumentRevision failed: " << result.error().error_message() );

        kiapi::common::commands::DocumentRevisionResponse response;
        BOOST_REQUIRE( result->message().UnpackTo( &response ) );
        return response.revision();
    };

    // Freshly opened, and reading does not count as a change
    BOOST_CHECK_EQUAL( revision(), 0u );
    BOOST_CHECK_EQUAL( revision(), 0u );

    // A settings change outside of a commit
    kiapi::board::commands::SetBoardOrigin origin;
    *origin.mutable_board() = pcbDocument( board );
    origin.set_type( kiapi::board::commands::BOT_GRID );
    origin.mutable_origin()->set_x_nm( 1000000 );
    origin.mutable_origin()->set_y_nm( 2000000 );

    kiapi::common::ApiRequest request = makeRequest( origin );
    BOOST_REQUIRE( handler.Handle( request ).has_value() );
    BOOST_CHECK_EQUAL( revision(), 1u );

    // A commit: the revision advances when it is pushed, not when it is opened
    request = makeBeginCommitRequest();
    API_RESULT begin = handler.Handle( request );
    BOOST_REQUIRE( begin.has_value() );

    kiapi::common::commands::BeginCommitResponse beginResponse;
    BOOST_REQUIRE( begin->message().UnpackTo( &beginResponse ) );
    BOOST_CHECK_EQUAL( revision(), 1u );

    kiapi::common::commands::EndCommit end;
    *end.mutable_id() = beginResponse.id();
    end.set_action( kiapi::common::commands::CMA_COMMIT );

    request = makeRequest( end );
    BOOST_REQUIRE( handler.Handle( request ).has_value() );
    BOOST_CHECK_EQUAL( revision(), 2u );

    // Zone refills change the board too
    request = makeRefillRequest( board, {} );
    BOOST_REQUIRE( handler.Handle( request ).has_value() );
    BOOST_CHECK_EQUAL( revision(), 3u );

    // Documents that are not open are an error; other document types belong to other handlers
    query.mutable_document()->set_board_filename( "not_open.kicad_pcb" );
    request = makeRequest( query );
    API_RESULT result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );

    query.mutable_document()->set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
    request = makeRequest( query );
    result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );
}


BOOST_AUTO_TEST_CASE( RunBoardJobDrcPopulatesMarkers )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    API_HANDLER_PCB handler( m_context );

    auto handle = [&]( const auto& aCommand, auto& aResponse )
    {
        kiapi::common::ApiRequest request = makeRequest( aCommand );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "request failed: " << result.error().error_message() );
        BOOST_REQUIRE( result->message().UnpackTo( &aResponse ) );
    };

    // Nothing has been checked yet
    kiapi::board::commands::GetDrcMarkers get;
    *get.mutable_board() = pcbDocument( board );

    kiapi::board::commands::DrcResultsResponse before;
    handle( get, before );
    BOOST_CHECK_EQUAL( before.markers_size(), static_cast<int>( board->Markers().size() ) );

    // The kitchen sink has violations; running DRC places markers on the board
    kiapi::board::commands::RunBoardJobDrc run;
    *run.mutable_board() = pcbDocument( board );
    run.set_report_all_track_errors( true );

    kiapi::board::commands::DrcResultsResponse results;
    handle( run, results );

    BOOST_CHECK_GT( results.markers_size(), 0 );
    BOOST_CHECK_EQUAL( results.markers_size(), static_cast<int>( board->Markers().size() ) );
    BOOST_CHECK_EQUAL( results.error_count() + results.warning_count() + results.exclusion_count(),
                       static_cast<uint32_t>( results.markers_size() ) );

    // Every marker carries its identity and effective severity
    for( const kiapi::board::DrcMarker& marker : results.markers() )
    {
        BOOST_CHECK( !marker.id().value().empty() );
        BOOST_CHECK( marker.severity() != kiapi::common::types::RS_UNKNOWN );
        BOOST_CHECK( !marker.description().empty() );
        BOOST_CHECK( !marker.excluded() );
    }

    // GetDrcMarkers reports the same set without re-running
    kiapi::board::commands::DrcResultsResponse after;
    handle( get, after );
    BOOST_CHECK_EQUAL( after.markers_size(), results.markers_size() );
    BOOST_CHECK_EQUAL( after.error_count(), results.error_count() );

    // Excluding a marker moves it into the exclusion count and records the exclusion
    kiapi::board::commands::SetDrcMarkerExcluded exclude;
    *exclude.mutable_board() = pcbDocument( board );
    *exclude.add_markers() = results.markers( 0 ).id();
    exclude.set_excluded( true );
    exclude.set_comment( "known" );

    google::protobuf::Empty empty;
    handle( exclude, empty );
    handle( get, after );

    BOOST_CHECK_EQUAL( after.exclusion_count(), 1u );
    BOOST_CHECK_EQUAL( after.error_count() + after.warning_count(), results.error_count() + results.warning_count() - 1 );
    BOOST_CHECK_EQUAL( board->GetDesignSettings().m_DrcExclusions.size(), 1u );

    bool sawExcluded = false;

    for( const kiapi::board::DrcMarker& marker : after.markers() )
    {
        if( marker.id().value() == results.markers( 0 ).id().value() )
        {
            sawExcluded = true;
            BOOST_CHECK( marker.excluded() );
            BOOST_CHECK_EQUAL( marker.exclusion_comment(), "known" );
            BOOST_CHECK_EQUAL( marker.severity(), kiapi::common::types::RS_EXCLUSION );
        }
    }

    BOOST_CHECK( sawExcluded );

    // Exclusions survive a re-run
    handle( run, results );
    BOOST_CHECK_EQUAL( results.exclusion_count(), 1u );

    // An injected marker is reported until the next run replaces the markers
    kiapi::board::commands::InjectDrcError inject;
    *inject.mutable_board() = pcbDocument( board );
    inject.set_severity( kiapi::board::commands::DRS_ERROR );
    inject.set_message( "injected" );
    inject.mutable_position()->set_x_nm( 1000000 );
    inject.mutable_position()->set_y_nm( 1000000 );

    kiapi::board::commands::InjectDrcErrorResponse injected;
    handle( inject, injected );
    handle( get, after );
    BOOST_CHECK_EQUAL( after.markers_size(), results.markers_size() + 1 );

    // Injecting pushes its own commit, so a run is not blocked afterwards, and an open commit
    // without staged changes does not block it either
    kiapi::common::ApiRequest beginRequest = makeBeginCommitRequest();
    API_RESULT                begin = handler.Handle( beginRequest );
    BOOST_REQUIRE( begin.has_value() );

    handle( run, after );
    BOOST_CHECK_EQUAL( after.markers_size(), results.markers_size() );

    for( const kiapi::board::DrcMarker& marker : after.markers() )
        BOOST_CHECK_NE( marker.description(), "injected" );

    kiapi::common::commands::BeginCommitResponse beginResponse;
    BOOST_REQUIRE( begin->message().UnpackTo( &beginResponse ) );

    kiapi::common::commands::EndCommit end;
    *end.mutable_id() = beginResponse.id();
    end.set_action( kiapi::common::commands::CMA_DROP );

    kiapi::common::commands::EndCommitResponse ended;
    handle( end, ended );

    // Unknown markers are an error
    exclude.mutable_markers( 0 )->set_value( "deadbeef-0000-0000-0000-000000000000" );
    kiapi::common::ApiRequest request = makeRequest( exclude );
    API_RESULT                result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


BOOST_AUTO_TEST_CASE( DrcSeveritiesRoundTrip )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    API_HANDLER_PCB handler( m_context );

    auto handle = [&]( const auto& aCommand, auto& aResponse )
    {
        kiapi::common::ApiRequest request = makeRequest( aCommand );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "request failed: " << result.error().error_message() );
        BOOST_REQUIRE( result->message().UnpackTo( &aResponse ) );
    };

    kiapi::board::commands::GetDrcSeverities get;
    *get.mutable_board() = pcbDocument( board );

    kiapi::board::commands::DrcSeveritiesResponse severities;
    handle( get, severities );

    // Every user-settable rule type is listed once
    int settableRuleTypes = 0;

    for( const RC_ITEM& item : DRC_ITEM::GetItemsWithSeverities() )
    {
        // The list carries the setup panel's section headings, which have no error code
        if( item.GetErrorCode() != 0 )
            settableRuleTypes++;
    }

    BOOST_CHECK_EQUAL( severities.severities_size(), settableRuleTypes );

    std::set<int> seen;

    for( const kiapi::board::DrcSeveritySetting& setting : severities.severities() )
    {
        BOOST_CHECK( setting.rule_type() != kiapi::board::DRCET_UNKNOWN );
        BOOST_CHECK( seen.insert( setting.rule_type() ).second );
    }

    // Change one; the others keep their value
    kiapi::board::commands::SetDrcSeverities set;
    *set.mutable_board() = pcbDocument( board );
    kiapi::board::DrcSeveritySetting* change = set.add_severities();
    change->set_rule_type( kiapi::board::DRCET_CLEARANCE );
    change->set_severity( kiapi::common::types::RS_IGNORE );

    kiapi::board::commands::DrcSeveritiesResponse updated;
    handle( set, updated );
    BOOST_CHECK_EQUAL( updated.severities_size(), severities.severities_size() );
    BOOST_CHECK_EQUAL( board->GetDesignSettings().GetSeverity( DRCE_CLEARANCE ), RPT_SEVERITY_IGNORE );

    for( const kiapi::board::DrcSeveritySetting& setting : updated.severities() )
    {
        if( setting.rule_type() == kiapi::board::DRCET_CLEARANCE )
            BOOST_CHECK_EQUAL( setting.severity(), kiapi::common::types::RS_IGNORE );
    }

    // Exclusion is not a valid severity to set
    change->set_severity( kiapi::common::types::RS_EXCLUSION );
    kiapi::common::ApiRequest request = makeRequest( set );
    API_RESULT                result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


// Since 11.0: ParseAndCreateItemsFromString parses the clipboard format written by
// SaveItemsToString and creates the items as CreateItems would; a copy of items already on the
// board gets new ids, as the Paste action does.
BOOST_AUTO_TEST_CASE( ParseAndCreateItemsFromStringPastesCopies )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    API_HANDLER_PCB handler( m_context );

    auto handle = [&]( const auto& aCommand, auto& aResponse )
    {
        kiapi::common::ApiRequest request = makeRequest( aCommand );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "request failed: " << result.error().error_message() );
        BOOST_REQUIRE( result->message().UnpackTo( &aResponse ) );
    };

    BOOST_REQUIRE( !board->Footprints().empty() );
    FOOTPRINT* source = board->Footprints()[0];
    size_t     footprintsBefore = board->Footprints().size();

    kiapi::common::commands::SaveItemsToString save;
    *save.mutable_header()->mutable_document() = pcbDocument( board );
    save.add_items()->set_value( source->m_Uuid.AsStdString() );

    kiapi::common::commands::SavedSelectionResponse saved;
    handle( save, saved );
    BOOST_REQUIRE( !saved.contents().empty() );

    kiapi::common::commands::ParseAndCreateItemsFromString paste;
    *paste.mutable_document() = pcbDocument( board );
    paste.set_contents( saved.contents() );

    kiapi::common::commands::CreateItemsResponse created;
    handle( paste, created );

    BOOST_REQUIRE_EQUAL( created.created_items_size(), 1 );
    BOOST_CHECK_EQUAL( created.created_items( 0 ).status().code(), kiapi::common::commands::ISC_OK );
    BOOST_CHECK_EQUAL( board->Footprints().size(), footprintsBefore + 1 );

    kiapi::board::types::FootprintInstance pasted;
    BOOST_REQUIRE( created.created_items( 0 ).item().UnpackTo( &pasted ) );
    BOOST_CHECK_NE( pasted.id().value(), source->m_Uuid.AsStdString() );
    BOOST_CHECK_EQUAL( pasted.definition().id().entry_name(), source->GetFPID().GetUniStringLibItemName().ToStdString() );

    // Text that is not a board is a bad request, not a crash or a silent no-op
    paste.set_contents( "(not a board" );
    kiapi::common::ApiRequest request = makeRequest( paste );
    API_RESULT                result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
    BOOST_CHECK_EQUAL( board->Footprints().size(), footprintsBefore + 1 );
}


// Since 11.0: GetActions lists the board editor's actions and which of them run headless;
// RunAction runs those on the headless tool manager and refuses the others cleanly.
BOOST_AUTO_TEST_CASE( GetActionsAndHeadlessRunAction )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    API_HANDLER_PCB handler( m_context );

    auto handle = [&]( const auto& aCommand, auto& aResponse )
    {
        kiapi::common::ApiRequest request = makeRequest( aCommand );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "request failed: " << result.error().error_message() );
        BOOST_REQUIRE( result->message().UnpackTo( &aResponse ) );
    };

    kiapi::common::commands::GetActions getActions;
    *getActions.mutable_document() = pcbDocument( board );

    kiapi::common::commands::GetActionsResponse actions;
    handle( getActions, actions );
    BOOST_REQUIRE_GT( actions.actions_size(), 0 );

    std::map<std::string, kiapi::common::commands::ActionInfo> byName;

    for( const kiapi::common::commands::ActionInfo& info : actions.actions() )
    {
        BOOST_CHECK( info.name().starts_with( "pcbnew." ) || info.name().starts_with( "common." ) );
        byName[info.name()] = info;
    }

    BOOST_REQUIRE( byName.contains( "pcbnew.GlobalEdit.cleanupTracksAndVias" ) );
    BOOST_CHECK( byName["pcbnew.GlobalEdit.cleanupTracksAndVias"].headless_capable() );
    BOOST_CHECK( !byName["pcbnew.GlobalEdit.cleanupTracksAndVias"].label().empty() );
    BOOST_REQUIRE( byName.contains( "pcbnew.EditorControl.boardSetup" ) );
    BOOST_CHECK( !byName["pcbnew.EditorControl.boardSetup"].headless_capable() );

    // A schematic document is another handler's business
    getActions.mutable_document()->set_type( kiapi::common::types::DOCTYPE_SCHEMATIC );
    kiapi::common::ApiRequest request = makeRequest( getActions );
    API_RESULT                result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );

    // A duplicate track gives the cleanup something to remove
    BOOST_REQUIRE( !board->Tracks().empty() );
    size_t     tracksBefore = board->Tracks().size();
    PCB_TRACK* duplicate = static_cast<PCB_TRACK*>( board->Tracks()[0]->Duplicate( IGNORE_PARENT_GROUP ) );
    board->Add( duplicate );
    BOOST_REQUIRE_EQUAL( board->Tracks().size(), tracksBefore + 1 );

    kiapi::common::commands::GetDocumentRevision getRevision;
    *getRevision.mutable_document() = pcbDocument( board );
    kiapi::common::commands::DocumentRevisionResponse revisionBefore, revisionAfter;
    handle( getRevision, revisionBefore );

    kiapi::common::commands::RunAction run;
    run.set_action( "pcbnew.GlobalEdit.cleanupTracksAndVias" );

    kiapi::common::commands::RunActionResponse runResponse;
    handle( run, runResponse );
    BOOST_CHECK_EQUAL( runResponse.status(), kiapi::common::commands::RAS_OK );
    BOOST_CHECK_LT( board->Tracks().size(), tracksBefore + 1 );

    handle( getRevision, revisionAfter );
    BOOST_CHECK_GT( revisionAfter.revision(), revisionBefore.revision() );

    // Unknown name: reported in the response
    run.set_action( "pcbnew.GlobalEdit.noSuchAction" );
    handle( run, runResponse );
    BOOST_CHECK_EQUAL( runResponse.status(), kiapi::common::commands::RAS_INVALID );

    // A dialog-driven action cannot run headless
    run.set_action( "pcbnew.EditorControl.boardSetup" );
    request = makeRequest( run );
    result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNIMPLEMENTED );

    // Another editor's action is passed on
    run.set_action( "eeschema.EditorControl.annotate" );
    request = makeRequest( run );
    result = handler.Handle( request );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_UNHANDLED );
}


// Since 11.0: GetItems can page its result and return only what changed since a revision;
// GetItemCounts counts without serializing.
BOOST_AUTO_TEST_CASE( GetItemsPagingAndChangesSinceRevision )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    API_HANDLER_PCB handler( m_context );

    auto handle = [&]( const auto& aCommand, auto& aResponse )
    {
        kiapi::common::ApiRequest request = makeRequest( aCommand );
        API_RESULT                result = handler.Handle( request );

        BOOST_REQUIRE_MESSAGE( result.has_value(), "request failed: " << result.error().error_message() );
        BOOST_REQUIRE( result->message().UnpackTo( &aResponse ) );
    };

    size_t footprintCount = board->Footprints().size();
    BOOST_REQUIRE_GT( footprintCount, 2 );

    kiapi::common::commands::GetItemCounts getCounts;
    *getCounts.mutable_document() = pcbDocument( board );

    kiapi::common::commands::GetItemCountsResponse counts;
    handle( getCounts, counts );

    std::map<int, uint32_t> byType;

    for( const kiapi::common::commands::ItemCount& count : counts.counts() )
        byType[count.type()] = count.count();

    BOOST_CHECK_EQUAL( byType[kiapi::common::types::KOT_PCB_FOOTPRINT], footprintCount );
    BOOST_CHECK_EQUAL( byType[kiapi::common::types::KOT_PCB_TRACE] + byType[kiapi::common::types::KOT_PCB_VIA]
                               + byType[kiapi::common::types::KOT_PCB_ARC],
                       board->Tracks().size() );
    BOOST_CHECK_GT( byType[kiapi::common::types::KOT_PCB_PAD], 0 );

    // A page of footprints
    kiapi::common::commands::GetItems getItems;
    *getItems.mutable_header()->mutable_document() = pcbDocument( board );
    getItems.add_types( kiapi::common::types::KOT_PCB_FOOTPRINT );
    getItems.mutable_page()->set_offset( 1 );
    getItems.mutable_page()->set_limit( 2 );

    kiapi::common::commands::GetItemsResponse page;
    handle( getItems, page );
    BOOST_CHECK_EQUAL( page.items_size(), 2 );
    BOOST_CHECK_EQUAL( page.total(), footprintCount );

    getItems.mutable_page()->set_offset( footprintCount - 1 );
    getItems.mutable_page()->set_limit( 0 );
    handle( getItems, page );
    BOOST_CHECK_EQUAL( page.items_size(), 1 );

    // Nothing changed since the current revision
    getItems.clear_page();
    getItems.add_types( kiapi::common::types::KOT_PCB_PAD );
    getItems.set_since_revision( page.revision() );
    handle( getItems, page );
    BOOST_CHECK_EQUAL( page.items_size(), 0 );
    BOOST_CHECK_EQUAL( page.total(), 0 );

    uint64_t before = page.revision();

    // Move one footprint through UpdateItems: it and its pads changed, nothing else
    FOOTPRINT* footprint = board->Footprints()[0];
    kiapi::board::types::FootprintInstance moved;

    {
        google::protobuf::Any any;
        footprint->Serialize( any );
        BOOST_REQUIRE( any.UnpackTo( &moved ) );
        moved.mutable_position()->set_x_nm( moved.position().x_nm() + 1000000 );
    }

    kiapi::common::commands::UpdateItems update;
    *update.mutable_header()->mutable_document() = pcbDocument( board );
    update.add_items()->PackFrom( moved );

    kiapi::common::commands::UpdateItemsResponse updated;
    handle( update, updated );
    BOOST_REQUIRE_EQUAL( updated.status(), kiapi::common::types::IRS_OK );

    handle( getItems, page );
    BOOST_CHECK_EQUAL( page.total(), 1 + footprint->Pads().size() );
    BOOST_CHECK_EQUAL( page.deleted_ids_size(), 0 );
    BOOST_CHECK_GT( page.revision(), before );

    // Delete a track: it is reported by id
    BOOST_REQUIRE( !board->Tracks().empty() );
    std::string trackId = board->Tracks()[0]->m_Uuid.AsStdString();

    kiapi::common::commands::DeleteItems del;
    *del.mutable_header()->mutable_document() = pcbDocument( board );
    del.add_item_ids()->set_value( trackId );

    kiapi::common::commands::DeleteItemsResponse deleted;
    handle( del, deleted );

    getItems.clear_types();
    getItems.add_types( kiapi::common::types::KOT_PCB_TRACE );
    handle( getItems, page );
    BOOST_CHECK_EQUAL( page.total(), 0 );
    BOOST_REQUIRE_EQUAL( page.deleted_ids_size(), 1 );
    BOOST_CHECK_EQUAL( page.deleted_ids( 0 ).value(), trackId );
}


/// The bounding box of a set of shapes, ignoring the last aTrailing of them
BOX2I shapesBoundingBox( const kiapi::common::types::CompoundShape& aShapes, int aTrailingToSkip )
{
    BOX2I box;
    bool  empty = true;

    auto add =
            [&]( const kiapi::common::types::Vector2& aPoint )
            {
                VECTOR2I point( aPoint.x_nm(), aPoint.y_nm() );

                if( empty )
                {
                    box = BOX2I( point, VECTOR2I( 0, 0 ) );
                    empty = false;
                }
                else
                {
                    box.Merge( point );
                }
            };

    for( int ii = 0; ii < aShapes.shapes_size() - aTrailingToSkip; ++ii )
    {
        const kiapi::common::types::GraphicShape& shape = aShapes.shapes( ii );

        if( shape.has_segment() )
        {
            add( shape.segment().start() );
            add( shape.segment().end() );
        }
        else if( shape.has_polygon() )
        {
            for( const kiapi::common::types::PolygonWithHoles& poly : shape.polygon().polygons() )
            {
                for( const kiapi::common::types::PolyLineNode& node : poly.outline().nodes() )
                {
                    if( node.has_point() )
                        add( node.point() );
                }
            }
        }
    }

    return box;
}


/// Ask the common handler for the glyphs of a text box, and report where they landed
BOX2I textBoxGlyphBoundingBox( const PCB_TEXTBOX* aTextBox )
{
    kiapi::board::types::BoardTextBox boardTextBox;
    aTextBox->Serialize( boardTextBox );

    kiapi::common::commands::GetTextAsShapes command;
    *command.add_text()->mutable_textbox() = boardTextBox.textbox();

    API_HANDLER_COMMON        handler;
    kiapi::common::ApiRequest request = makeRequest( command );
    API_RESULT                result = handler.Handle( request );

    BOOST_REQUIRE_MESSAGE( result.has_value(), "GetTextAsShapes returned " << result.error().error_message() );

    kiapi::common::commands::GetTextAsShapesResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE_EQUAL( response.text_with_shapes_size(), 1 );

    // The handler adds the four border segments after the glyphs
    return shapesBoundingBox( response.text_with_shapes( 0 ).shapes(), 4 );
}


/// The corners of a compound shape, without the width its strokes are drawn at.  SHAPE::BBox()
/// grows a segment by half its width, which the points GetTextAsShapes sends do not carry.
BOX2I compoundPointBoundingBox( const SHAPE_COMPOUND& aCompound )
{
    BOX2I box;
    bool  empty = true;

    auto add =
            [&]( const VECTOR2I& aPoint )
            {
                if( empty )
                {
                    box = BOX2I( aPoint, VECTOR2I( 0, 0 ) );
                    empty = false;
                }
                else
                {
                    box.Merge( aPoint );
                }
            };

    for( const SHAPE* shape : aCompound.Shapes() )
    {
        if( const SHAPE_SEGMENT* segment = dynamic_cast<const SHAPE_SEGMENT*>( shape ) )
        {
            add( segment->GetSeg().A );
            add( segment->GetSeg().B );
        }
        else if( const SHAPE_LINE_CHAIN* chain = dynamic_cast<const SHAPE_LINE_CHAIN*>( shape ) )
        {
            for( int ii = 0; ii < chain->PointCount(); ++ii )
                add( chain->CPoint( ii ) );
        }
        else if( shape )
        {
            BOOST_TEST_MESSAGE( "unexpected shape type in the text shape" );
        }
    }

    return box;
}


/// The glyphs the plotter draws: the item's own shape, laid out with the pen it plots with
void checkGlyphsMatch( const wxString& aWhat, const BOX2I& aFromApi, const PCB_TEXTBOX* aTextBox )
{
    PCB_TEXTBOX asPlotted( *aTextBox );
    asPlotted.SetTextThickness( aTextBox->GetEffectiveTextPenWidth() );

    BOX2I expected = compoundPointBoundingBox( *asPlotted.GetEffectiveTextShape( false ) );

    BOOST_TEST_CONTEXT( aWhat << ": API " << aFromApi.Format() << " vs item " << expected.Format() )
    {
        BOOST_CHECK_LE( std::abs( aFromApi.GetLeft() - expected.GetLeft() ), 1000 );
        BOOST_CHECK_LE( std::abs( aFromApi.GetTop() - expected.GetTop() ), 1000 );
        BOOST_CHECK_LE( std::abs( aFromApi.GetRight() - expected.GetRight() ), 1000 );
        BOOST_CHECK_LE( std::abs( aFromApi.GetBottom() - expected.GetBottom() ), 1000 );
    }
}


/*
 * Long-running API tasks: StartRefillZonesTask must fill the requested zones via the task
 * scheduler and report COMPLETED; StartDrcTask must run DRC headlessly and produce a result
 * retrievable through GetDrcTaskResult.
 */

BOOST_AUTO_TEST_CASE( StartRefillZonesTaskCompletes )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::tasks::StartRefillZonesTask command;
    command.mutable_board()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    command.mutable_board()->set_board_filename(
            wxFileName( board->GetFileName() ).GetFullName().ToStdString() );
    command.add_zones()->set_value( F_CU_ZONE.ToStdString() );
    command.add_zones()->set_value( IN1_CU_ZONE.ToStdString() );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    API_RESULT result = handler.Handle( request );

    BOOST_REQUIRE( result.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE( !response.token().value().empty() );

    // No event loop here: drain the scheduler synchronously until the task finishes
    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_COMPLETED );

    ZONE* fCu   = zoneByUuid( board, F_CU_ZONE );
    ZONE* in1Cu = zoneByUuid( board, IN1_CU_ZONE );
    ZONE* bCu   = zoneByUuid( board, B_CU_ZONE );

    BOOST_REQUIRE( fCu && in1Cu && bCu );
    BOOST_CHECK( fCu->IsFilled() );
    BOOST_CHECK( in1Cu->IsFilled() );
    BOOST_CHECK( !bCu->IsFilled() );
}


BOOST_AUTO_TEST_CASE( StartRefillZonesTaskUnknownIdRejected )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::tasks::StartRefillZonesTask command;
    command.mutable_board()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    command.mutable_board()->set_board_filename(
            wxFileName( board->GetFileName() ).GetFullName().ToStdString() );
    command.add_zones()->set_value( "deadbeef-0000-0000-0000-000000000000" );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    API_RESULT result = handler.Handle( request );

    // Validation happens at request time, before any task starts
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


BOOST_AUTO_TEST_CASE( StartRefillZonesTaskEmptyListFillsAllZones )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    API_HANDLER_PCB handler( m_context );

    // An empty zone list means "all zones", matching the synchronous RefillZones command
    kiapi::common::ApiRequest request = makeStartRefillZonesTaskRequest( *board );
    API_RESULT result = handler.Handle( request );
    BOOST_REQUIRE( result.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE( !response.token().value().empty() );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_COMPLETED );

    for( ZONE* zone : board->Zones() )
    {
        if( !zone->GetIsRuleArea() )
            BOOST_CHECK_MESSAGE( zone->IsFilled(), "zone " << zone->GetZoneName() << " was not filled" );
    }

    // Headless contexts track modification themselves; the task must report it like the
    // synchronous command so clients know the board needs saving.
    kiapi::common::commands::GetDocumentModifiedState stateCommand;
    *stateCommand.mutable_document() = makeBoardDocument( *board );

    kiapi::common::ApiRequest stateRequest;
    stateRequest.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( stateRequest.mutable_message()->PackFrom( stateCommand ) );

    API_RESULT stateResult = handler.Handle( stateRequest );
    BOOST_REQUIRE( stateResult.has_value() );

    kiapi::common::commands::GetDocumentModifiedStateResponse state;
    BOOST_REQUIRE( stateResult->message().UnpackTo( &state ) );
    BOOST_CHECK_EQUAL( state.state(), kiapi::common::commands::DMS_MODIFIED );
}


BOOST_AUTO_TEST_CASE( StartDrcTaskCompletesWithResults )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::tasks::StartDrcTask command;
    command.mutable_board()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
    command.mutable_board()->set_board_filename(
            wxFileName( board->GetFileName() ).GetFullName().ToStdString() );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    API_RESULT result = handler.Handle( request );
    BOOST_REQUIRE( result.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE( !response.token().value().empty() );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_COMPLETED );

    // Fetch the result via a GetDrcTaskResult request, like a real client
    kiapi::board::tasks::GetDrcTaskResult resultRequest;
    resultRequest.mutable_token()->set_value( response.token().value() );

    kiapi::common::ApiRequest resultApiRequest;
    resultApiRequest.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( resultApiRequest.mutable_message()->PackFrom( resultRequest ) );

    API_RESULT resultResponse = handler.Handle( resultApiRequest );
    BOOST_REQUIRE( resultResponse.has_value() );

    kiapi::board::tasks::DrcTaskResult drcResult;
    BOOST_REQUIRE( resultResponse->message().UnpackTo( &drcResult ) );

    // issue5830 has unfilled zones and minimal clearances: DRC must find violations, and
    // the run must have produced board markers retrievable via the standard item API
    BOOST_CHECK_GT( drcResult.violations_size(), 0 );
    BOOST_CHECK_EQUAL( board->Markers().size(), drcResult.violations_size() );

    // Each violation entry must carry a description and a valid error type
    for( const kiapi::board::DrcMarker& violation : drcResult.violations() )
    {
        BOOST_CHECK( !violation.description().empty() );
        BOOST_CHECK( violation.error_type() != kiapi::board::DrcErrorType::DRCET_UNKNOWN );
    }
}


BOOST_AUTO_TEST_CASE( GetTextAsShapesPlacesTextBoxes )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    int boxes = 0;
    int cells = 0;

    for( BOARD_ITEM* item : board->Drawings() )
    {
        if( item->Type() == PCB_TEXTBOX_T )
        {
            PCB_TEXTBOX* textBox = static_cast<PCB_TEXTBOX*>( item );

            if( textBox->GetText().IsEmpty() )
                continue;

            BOX2I glyphs = textBoxGlyphBoundingBox( textBox );
            checkGlyphsMatch( textBox->GetText(), glyphs, textBox );

            // ...and that means inside the box the client sent, not around the origin
            BOOST_CHECK( textBox->GetBoundingBox().Contains( glyphs ) );
            boxes++;
        }
        else if( item->Type() == PCB_TABLE_T )
        {
            for( PCB_TABLECELL* cell : static_cast<PCB_TABLE*>( item )->GetCells() )
            {
                if( cell->GetText().IsEmpty() )
                    continue;

                BOX2I glyphs = textBoxGlyphBoundingBox( cell );
                checkGlyphsMatch( cell->GetText(), glyphs, cell );
                BOOST_CHECK( cell->GetBoundingBox().Contains( glyphs ) );
                cells++;
            }
        }
    }

    BOOST_CHECK_GT( boxes, 0 );
    BOOST_CHECK_GT( cells, 0 );

    // A rotated box turns its text with it
    for( BOARD_ITEM* item : board->Drawings() )
    {
        if( item->Type() != PCB_TEXTBOX_T )
            continue;

        PCB_TEXTBOX* textBox = static_cast<PCB_TEXTBOX*>( item );

        if( textBox->GetText().IsEmpty() )
            continue;

        BOX2I before = textBoxGlyphBoundingBox( textBox );

        textBox->Rotate( textBox->GetPosition(), EDA_ANGLE( 30, DEGREES_T ) );

        BOX2I rotated = textBoxGlyphBoundingBox( textBox );
        checkGlyphsMatch( textBox->GetText() + wxS( " (rotated)" ), rotated, textBox );
        BOOST_CHECK( rotated.GetCenter() != before.GetCenter() );
        break;
    }
}


BOOST_AUTO_TEST_CASE( BarcodeCarriesItsEncodedGeometry )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    int barcodes = 0;

    for( BOARD_ITEM* item : board->Drawings() )
    {
        if( item->Type() != PCB_BARCODE_T )
            continue;

        PCB_BARCODE* barcode = static_cast<PCB_BARCODE*>( item );

        google::protobuf::Any any;
        barcode->Serialize( any );

        kiapi::board::types::Barcode message;
        BOOST_REQUIRE( any.UnpackTo( &message ) );

        // The encoded modules come back, so a client does not need its own encoder
        BOOST_REQUIRE_MESSAGE( message.shapes().polygons_size() > 0,
                               "no geometry for barcode '" << message.text() << "'" );

        SHAPE_POLY_SET polygons = kiapi::common::UnpackPolySet( message.shapes() );
        BOOST_CHECK( polygons.BBox() == barcode->GetBoundingBox() );

        // Deserializing ignores it: the geometry follows from the payload
        PCB_BARCODE copy( nullptr );
        BOOST_REQUIRE( copy.Deserialize( any ) );
        BOOST_CHECK( copy.GetText() == barcode->GetText() );

        barcodes++;
    }

    BOOST_CHECK_EQUAL( barcodes, 2 );
}


BOOST_AUTO_TEST_CASE( KnockoutTextCarriesThePolygonsThePlotterFills )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    int knockouts = 0;
    int plain = 0;

    for( BOARD_ITEM* item : board->Drawings() )
    {
        if( item->Type() != PCB_TEXTBOX_T )
            continue;

        PCB_TEXTBOX* textbox = static_cast<PCB_TEXTBOX*>( item );

        kiapi::board::types::BoardTextBox message;
        textbox->Serialize( message );

        if( !textbox->IsKnockout() )
        {
            // Nothing is knocked out, so there is nothing to resolve
            BOOST_CHECK_EQUAL( message.knockout_shapes().polygons_size(), 0 );
            plain++;
            continue;
        }

        // What BRDITEMS_PLOTTER::PlotText fills for a knockout
        SHAPE_POLY_SET expected;
        textbox->TransformTextToPolySet( expected, 0, textbox->GetMaxError(), ERROR_INSIDE );

        SHAPE_POLY_SET fromApi = kiapi::common::UnpackPolySet( message.knockout_shapes() );

        BOOST_REQUIRE( fromApi.OutlineCount() > 0 );
        BOOST_CHECK_EQUAL( fromApi.OutlineCount(), expected.OutlineCount() );
        BOOST_CHECK( fromApi.BBox() == expected.BBox() );
        BOOST_CHECK_CLOSE( fromApi.Area(), expected.Area(), 1e-6 );

        // It really is the box minus the glyphs: the glyphs are somewhere, and the fill avoids
        // all of them
        SHAPE_POLY_SET glyphs;
        PCB_TEXTBOX    asPlain( *textbox );
        asPlain.SetIsKnockout( false );
        asPlain.TransformTextToPolySet( glyphs, 0, textbox->GetMaxError(), ERROR_INSIDE );

        BOOST_REQUIRE( glyphs.Area() > 0 );

        SHAPE_POLY_SET overlap = fromApi;
        overlap.BooleanIntersection( glyphs );
        BOOST_CHECK_SMALL( overlap.Area(), glyphs.Area() / 100 );

        // Deserializing ignores it: the geometry follows from the text
        google::protobuf::Any any;
        any.PackFrom( message );

        PCB_TEXTBOX copy( board );
        BOOST_REQUIRE( copy.Deserialize( any ) );
        BOOST_CHECK( copy.GetText() == textbox->GetText() );

        knockouts++;
    }

    BOOST_CHECK_EQUAL( knockouts, 1 );
    BOOST_CHECK( plain > 0 );
}


BOOST_AUTO_TEST_CASE( KnockoutTextItemCarriesThePolygonsThePlotterFills )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    PCB_TEXT* text = nullptr;

    for( BOARD_ITEM* item : board->Drawings() )
    {
        if( item->Type() == PCB_TEXT_T )
        {
            text = static_cast<PCB_TEXT*>( item );
            break;
        }
    }

    BOOST_REQUIRE( text );

    // The board has no knockout PCB_TEXT of its own, so make one out of a plain one
    kiapi::board::types::BoardText message;
    text->Serialize( message );
    BOOST_CHECK_EQUAL( message.knockout_shapes().polygons_size(), 0 );

    text->SetIsKnockout( true );
    text->Serialize( message );

    SHAPE_POLY_SET expected;
    text->TransformTextToPolySet( expected, 0, text->GetMaxError(), ERROR_INSIDE );

    SHAPE_POLY_SET fromApi = kiapi::common::UnpackPolySet( message.knockout_shapes() );

    BOOST_REQUIRE( fromApi.OutlineCount() > 0 );
    BOOST_CHECK_EQUAL( fromApi.OutlineCount(), expected.OutlineCount() );
    BOOST_CHECK( fromApi.BBox() == expected.BBox() );
    BOOST_CHECK_CLOSE( fromApi.Area(), expected.Area(), 1e-6 );

    // The margin box around the glyphs, with the glyphs taken out of it
    SHAPE_POLY_SET glyphs;
    PCB_TEXT       asPlain( *text );
    asPlain.SetIsKnockout( false );
    asPlain.TransformTextToPolySet( glyphs, 0, text->GetMaxError(), ERROR_INSIDE );

    BOOST_REQUIRE( glyphs.Area() > 0 );
    BOOST_CHECK( fromApi.BBox().Contains( glyphs.BBox() ) );

    SHAPE_POLY_SET overlap = fromApi;
    overlap.BooleanIntersection( glyphs );
    BOOST_CHECK_SMALL( overlap.Area(), glyphs.Area() / 100 );
}


BOOST_AUTO_TEST_CASE( DimensionCarriesTheTextThePlotterDraws )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    std::vector<std::pair<std::string, std::string>> found;

    for( BOARD_ITEM* item : board->Drawings() )
    {
        PCB_DIMENSION_BASE* dimension = dynamic_cast<PCB_DIMENSION_BASE*>( item );

        if( !dimension )
            continue;

        google::protobuf::Any any;
        dimension->Serialize( any );

        kiapi::board::types::Dimension message;
        BOOST_REQUIRE( any.UnpackTo( &message ) );

        // The composed string, not the bare measurement the text field carries
        BOOST_CHECK_EQUAL( message.resolved_text(),
                           std::string( dimension->GetShownText( FOR_CANVAS ).ToUTF8() ) );

        found.emplace_back( message.text().text(), message.resolved_text() );

        // Deserializing ignores it: the string follows from the measurement and the format
        PCB_DIMENSION_BASE* copy = static_cast<PCB_DIMENSION_BASE*>( dimension->Clone() );
        message.set_resolved_text( "not a dimension" );
        any.PackFrom( message );
        BOOST_REQUIRE( copy->Deserialize( any ) );
        BOOST_CHECK_EQUAL( std::string( copy->GetText().ToUTF8() ),
                           std::string( dimension->GetText().ToUTF8() ) );
        delete copy;
    }

    std::sort( found.begin(), found.end() );

    // The six dimensions on the kitchen sink board, covering all five types.  The bare
    // measurements alone do not tell a client what to draw: the leader and the centre dimension
    // both measure zero, but one plots its override text and the other plots nothing at all.
    std::vector<std::pair<std::string, std::string>> expected = {
        { "0.0000", "" },                 // centre
        { "0.0000", "Leader" },           // leader, with override text
        { "2.1506", "R 2.1506 mm" },      // radial, with a prefix
        { "246.1", "246.1 mils" },        // orthogonal
        { "26.5000", "26.5000 mm" },      // aligned
        { "26.6177", "26.6177 mm" }       // aligned
    };

    BOOST_CHECK_EQUAL_COLLECTIONS( found.begin(), found.end(), expected.begin(), expected.end() );
}


BOOST_AUTO_TEST_CASE( GetDrcTaskResultRejectsUnknownToken )
{
    loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::board::tasks::GetDrcTaskResult resultRequest;
    resultRequest.mutable_token()->set_value( "deadbeef-0000-0000-0000-000000000000" );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( resultRequest ) );

    API_RESULT result = handler.Handle( request );

    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_BAD_REQUEST );
}


BOOST_AUTO_TEST_CASE( StartDrcTaskRequiresFilledZones )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    auto makeStartRequest = [&]() -> kiapi::common::ApiRequest
    {
        kiapi::board::tasks::StartDrcTask command;
        command.mutable_board()->set_type( kiapi::common::types::DocumentType::DOCTYPE_PCB );
        command.mutable_board()->set_board_filename(
                wxFileName( board->GetFileName() ).GetFullName().ToStdString() );
        command.set_require_zones_filled( true );

        kiapi::common::ApiRequest request;
        request.mutable_header()->set_client_name( "kicad.qa" );
        BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );
        return request;
    };

    // Stale zones: unfill everything; the task must refuse to run DRC
    unfillAll( board );

    kiapi::common::ApiRequest request = makeStartRequest();
    API_RESULT result = handler.Handle( request );
    BOOST_REQUIRE( result.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_FAILED );
    BOOST_CHECK( status->error_message().find( "zone" ) != std::string::npos );

    // Filled zones: the task must now run
    for( ZONE* zone : board->Zones() )
    {
        if( !zone->GetIsRuleArea() )
        {
            ZONE_FILLER filler( board, nullptr );
            std::vector<ZONE*> toFill = { zone };
            BOOST_REQUIRE( filler.Fill( toFill ) );
        }
    }

    kiapi::common::ApiRequest request2 = makeStartRequest();
    API_RESULT result2 = handler.Handle( request2 );
    BOOST_REQUIRE( result2.has_value() );

    kiapi::common::tasks::StartTaskResponse response2;
    BOOST_REQUIRE( result2->message().UnpackTo( &response2 ) );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status2 = API_TASK_SCHEDULER::Instance().GetStatus( response2.token().value() );
    BOOST_REQUIRE( status2.has_value() );
    BOOST_CHECK_EQUAL( status2->state(), kiapi::common::tasks::TS_COMPLETED );
}


BOOST_AUTO_TEST_CASE( GetDrcTaskResultOnFailedTaskReturnsInternalError )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    unfillAll( board );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::ApiRequest startRequest =
            makeStartDrcTaskRequest( *board, false, true /* requireFilledZones */ );
    API_RESULT start = handler.Handle( startRequest );
    BOOST_REQUIRE( start.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( start->message().UnpackTo( &response ) );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_FAILED );

    kiapi::common::ApiRequest resultRequest =
            makeGetDrcTaskResultRequest( response.token().value() );
    API_RESULT result = handler.Handle( resultRequest );
    BOOST_REQUIRE( !result.has_value() );
    BOOST_CHECK_EQUAL( result.error().status(), kiapi::common::ApiStatusCode::AS_INTERNAL_ERROR );
    BOOST_CHECK( result.error().error_message().find( "zone" ) != std::string::npos );
}


BOOST_AUTO_TEST_CASE( StartDrcTaskWithParityWithoutKiwayFails )
{
    BOARD* board = loadBoard( wxS( "via_off_center" ) );

    // The QA loader reads boards from a stream, which leaves the board without a file name.
    // Set it so the parity lookup finds the schematic next to this board and reaches the
    // kiface step; the headless test context has no KIWAY.
    board->SetFileName( wxString::FromUTF8( KI_TEST::GetPcbnewTestDataDir() )
                        + wxS( "via_off_center.kicad_pcb" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::ApiRequest startRequest =
            makeStartDrcTaskRequest( *board, true /* testFootprints */, false );
    API_RESULT start = handler.Handle( startRequest );
    BOOST_REQUIRE( start.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( start->message().UnpackTo( &response ) );

    API_TASK_SCHEDULER::Instance().Pump();

    auto status = API_TASK_SCHEDULER::Instance().GetStatus( response.token().value() );
    BOOST_REQUIRE( status.has_value() );
    BOOST_CHECK_EQUAL( status->state(), kiapi::common::tasks::TS_FAILED );
    BOOST_CHECK_MESSAGE( status->error_message().find( "parity tests" ) != std::string::npos,
                         "unexpected error: " << status->error_message() );
}


BOOST_AUTO_TEST_CASE( StartTaskWhileAnotherIsRunningIsRejected )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    kiapi::common::ApiRequest startRequest = makeStartDrcTaskRequest( *board );
    API_RESULT first = handler.Handle( startRequest );
    BOOST_REQUIRE( first.has_value() );

    kiapi::common::tasks::StartTaskResponse response;
    BOOST_REQUIRE( first->message().UnpackTo( &response ) );
    BOOST_REQUIRE( !response.token().value().empty() );

    // The DRC run event has not been pumped, so the task is still running
    kiapi::common::ApiRequest secondRequest =
            makeStartRefillZonesTaskRequest( *board, { F_CU_ZONE } );
    API_RESULT second = handler.Handle( secondRequest );
    BOOST_REQUIRE( !second.has_value() );
    BOOST_CHECK_EQUAL( second.error().status(), kiapi::common::ApiStatusCode::AS_BUSY );

    // Result queries are served during a task, but report that it is not finished yet
    kiapi::common::ApiRequest runningRequest =
            makeGetDrcTaskResultRequest( response.token().value() );
    API_RESULT runningResult = handler.Handle( runningRequest );
    BOOST_REQUIRE( !runningResult.has_value() );
    BOOST_CHECK_EQUAL( runningResult.error().status(), kiapi::common::ApiStatusCode::AS_BUSY );

    API_TASK_SCHEDULER::Instance().Pump();

    kiapi::common::ApiRequest finishedRequest =
            makeGetDrcTaskResultRequest( response.token().value() );
    API_RESULT finishedResult = handler.Handle( finishedRequest );
    BOOST_REQUIRE( finishedResult.has_value() );
}


BOOST_AUTO_TEST_CASE( TaskQueriesAllowedDuringTask )
{
    loadBoard( wxS( "issue5830" ) );

    API_HANDLER_PCB handler( m_context );

    // Status/result retrieval is safe while a task runs
    BOOST_CHECK( handler.AllowsDuringTask( std::string( kiapi::board::tasks::GetDrcTaskResult().GetTypeName() ) ) );

    // Starting or mutating commands is not
    BOOST_CHECK( !handler.AllowsDuringTask( std::string( kiapi::board::tasks::StartDrcTask().GetTypeName() ) ) );
    BOOST_CHECK( !handler.AllowsDuringTask( std::string( kiapi::board::tasks::StartRefillZonesTask().GetTypeName() ) ) );
    BOOST_CHECK( !handler.AllowsDuringTask( std::string( kiapi::common::commands::GetItems().GetTypeName() ) ) );
}


BOOST_AUTO_TEST_CASE( DrcExclusionDropsMarkerReportFields )
{
    BOARD* board = loadBoard( wxS( "issue5830" ) );

    std::shared_ptr<DRC_ITEM> drcItem = DRC_ITEM::Create( DRCE_CLEARANCE );
    drcItem->SetItems( KIID( "12345678-1234-1234-1234-123456789abc" ),
                       KIID( "87654321-4321-4321-4321-cba987654321" ) );

    auto rule = std::make_shared<DRC_RULE>( wxS( "custom clearance" ) );
    drcItem->SetViolatingRule( rule.get() );

    PCB_MARKER* marker = new PCB_MARKER( drcItem, VECTOR2I( 1000, 1000 ) );
    board->Add( marker );
    marker->SetExcluded( true, "Test exclusion comment" );

    kiapi::board::DrcMarker msg;
    PCB_MARKER::ToProto( msg, *marker );
    BOOST_CHECK_EQUAL( msg.violating_rule(), "custom clearance" );
    BOOST_CHECK( !msg.description().empty() );
    BOOST_CHECK( msg.excluded() );

    DRC_EXCLUSION exclusion = DRC_EXCLUSION::FromMarker( *marker );
    const kiapi::board::DrcMarker& canonical = exclusion.ToProto().marker();

    BOOST_CHECK( canonical.violating_rule().empty() );
    BOOST_CHECK( canonical.description().empty() );
    BOOST_CHECK_EQUAL( canonical.severity(), kiapi::common::types::RuleSeverity::RS_UNKNOWN );
    BOOST_CHECK( !canonical.excluded() );

    // Canonicalization is stable across a proto round trip
    DRC_EXCLUSION roundTripped = DRC_EXCLUSION::FromProto( exclusion.ToProto() );
    BOOST_CHECK( roundTripped == exclusion );

    const kiapi::board::DrcMarker& roundTrippedMsg = roundTripped.ToProto().marker();
    BOOST_CHECK( roundTrippedMsg.violating_rule().empty() );
    BOOST_CHECK( roundTrippedMsg.description().empty() );
    BOOST_CHECK( !roundTrippedMsg.excluded() );
}


BOOST_AUTO_TEST_CASE( FootprintCoordinatesCapability )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    FOOTPRINT* footprint = nullptr;
    PAD*       pad = nullptr;

    for( FOOTPRINT* candidate : board->Footprints() )
    {
        if( !candidate->Pads().empty() && candidate->GetPosition() != VECTOR2I( 0, 0 ) )
        {
            footprint = candidate;
            pad = candidate->Pads().front();
            break;
        }
    }

    BOOST_REQUIRE( footprint && pad );
    BOOST_REQUIRE( pad->GetPosition() != pad->GetLibraryPosition() );

    auto getFootprint = [&]( bool aLocalCoordinates )
    {
        kiapi::common::commands::GetItems command;
        *command.mutable_header()->mutable_document() = makeBoardDocument( *board );
        command.add_types( kiapi::common::types::KiCadObjectType::KOT_PCB_FOOTPRINT );

        kiapi::common::ApiRequest request;
        request.mutable_header()->set_client_name( "kicad.qa" );

        if( aLocalCoordinates )
        {
            request.mutable_header()->add_client_capabilities(
                    kiapi::common::capabilities::ApiCapability::AC_FOOTPRINT_DEFINITION_LOCAL_COORDINATES );
        }

        BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

        API_HANDLER_PCB handler( m_context );
        API_RESULT      result = handler.Handle( request );
        BOOST_REQUIRE( result.has_value() );

        kiapi::common::commands::GetItemsResponse response;
        BOOST_REQUIRE( result->message().UnpackTo( &response ) );

        for( const google::protobuf::Any& item : response.items() )
        {
            kiapi::board::types::FootprintInstance proto;

            if( !item.UnpackTo( &proto ) || proto.id().value() != footprint->m_Uuid.AsStdString() )
                continue;

            for( const google::protobuf::Any& child : proto.definition().items() )
            {
                kiapi::board::types::Pad padProto;

                if( child.UnpackTo( &padProto ) && padProto.id().value() == pad->m_Uuid.AsStdString() )
                    return VECTOR2I( padProto.position().x_nm(), padProto.position().y_nm() );
            }
        }

        BOOST_FAIL( "requested footprint and pad were not returned" );
        return VECTOR2I();
    };

    BOOST_CHECK_EQUAL( getFootprint( false ), pad->GetPosition() );
    BOOST_CHECK_EQUAL( getFootprint( true ), pad->GetLibraryPosition() );
}


BOOST_AUTO_TEST_CASE( UpdateFootprintUsesLocalCoordinatesWhenNegotiated )
{
    BOARD* board = loadBoard( wxS( "api_kitchen_sink" ) );

    FOOTPRINT* footprint = nullptr;
    PAD*       pad = nullptr;

    for( FOOTPRINT* candidate : board->Footprints() )
    {
        if( !candidate->Pads().empty() && candidate->GetPosition() != VECTOR2I( 0, 0 ) )
        {
            footprint = candidate;
            pad = candidate->Pads().front();
            break;
        }
    }

    BOOST_REQUIRE( footprint && pad );

    const KIID     footprintId = footprint->m_Uuid;
    const KIID     padId = pad->m_Uuid;
    const VECTOR2I localPosition = pad->GetLibraryPosition();

    kiapi::board::types::FootprintInstance proto;
    google::protobuf::Any                any;
    footprint->Serialize( any, true );
    BOOST_REQUIRE( any.UnpackTo( &proto ) );

    proto.mutable_orientation()->set_value_degrees( 90.0 );
    BOOST_REQUIRE( any.PackFrom( proto ) );

    kiapi::common::commands::UpdateItems command;
    *command.mutable_header()->mutable_document() = makeBoardDocument( *board );
    command.add_items()->CopyFrom( any );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    request.mutable_header()->add_client_capabilities(
            kiapi::common::capabilities::ApiCapability::AC_FOOTPRINT_DEFINITION_LOCAL_COORDINATES );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    API_HANDLER_PCB handler( m_context );
    API_RESULT      result = handler.Handle( request );
    BOOST_REQUIRE( result.has_value() );

    kiapi::common::commands::UpdateItemsResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE_EQUAL( response.updated_items_size(), 1 );
    BOOST_REQUIRE_EQUAL( response.updated_items( 0 ).status().code(), kiapi::common::commands::ISC_OK );

    FOOTPRINT* updated = nullptr;

    for( FOOTPRINT* candidate : board->Footprints() )
    {
        if( candidate->m_Uuid == footprintId )
            updated = candidate;
    }

    BOOST_REQUIRE( updated );
    BOOST_CHECK_EQUAL( updated->GetOrientationDegrees(), 90.0 );

    PAD* updatedPad = nullptr;

    for( PAD* candidate : updated->Pads() )
    {
        if( candidate->m_Uuid == padId )
            updatedPad = candidate;
    }

    BOOST_REQUIRE( updatedPad );
    BOOST_CHECK_EQUAL( updatedPad->GetLibraryPosition(), localPosition );
    BOOST_CHECK_EQUAL( updatedPad->GetPosition(), updated->GetTransform().Apply( localPosition ) );
}


BOOST_AUTO_TEST_CASE( UpdateFootprintTextKeepsPlacement )
{
    BOARD* board = loadBoard( wxS( "orientation_drc" ) );

    PCB_TEXT* text = nullptr;

    for( FOOTPRINT* fp : board->Footprints() )
    {
        if( fp->GetOrientation() != ANGLE_90 )
            continue;

        for( BOARD_ITEM* item : fp->GraphicalItems() )
        {
            if( item->Type() == PCB_TEXT_T )
                text = static_cast<PCB_TEXT*>( item );
        }
    }

    BOOST_REQUIRE( text );

    const VECTOR2I  position = text->GetPosition();
    const EDA_ANGLE angle = text->GetTextAngle();

    kiapi::common::commands::UpdateItems command;
    *command.mutable_header()->mutable_document() = makeBoardDocument( *board );
    text->Serialize( *command.add_items() );

    kiapi::common::ApiRequest request;
    request.mutable_header()->set_client_name( "kicad.qa" );
    BOOST_REQUIRE( request.mutable_message()->PackFrom( command ) );

    API_HANDLER_PCB handler( m_context );
    API_RESULT      result = handler.Handle( request );

    BOOST_REQUIRE( result.has_value() );

    kiapi::common::commands::UpdateItemsResponse response;
    BOOST_REQUIRE( result->message().UnpackTo( &response ) );
    BOOST_REQUIRE_EQUAL( response.updated_items_size(), 1 );
    BOOST_REQUIRE_EQUAL( response.updated_items( 0 ).status().code(), kiapi::common::commands::ISC_OK );

    // Sending a text back unchanged must not move it
    BOOST_CHECK_EQUAL( text->GetPosition(), position );
    BOOST_CHECK_EQUAL( text->GetTextAngle().AsDegrees(), angle.AsDegrees() );
}


BOOST_AUTO_TEST_SUITE_END()
