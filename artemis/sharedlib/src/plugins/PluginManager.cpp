//
// Created by michi on 09.03.25.
//

#include "PluginManager.h"
#include <lib/dataflow/Node.h>
#include <lib/dataflow/Port.h>
#include <lib/dataflow/Type.h>
#include <lib/dataflow/Setting.h>
#include <lib/kaba/kaba.h>
#include <lib/kaba/lib/future.h>
#include <lib/math/vec2.h>
#include <lib/os/app.h>
#include <lib/os/filesystem.h>
#include <lib/os/msg.h>
#include <lib/ygraphics/graphics-impl.h>
#include <lib/ygraphics/Context.h>
#include <Session.h>
#include <data/field/ScalarField.h>
#include <data/field/VectorField.h>
#include <data/field/MultiField.h>
#include <data/grid/Grid.h>
#include <data/grid/RegularGrid.h>
#include <data/util/ColorMap.h>
#include <graph/Graph.h>
#include <graph/NodeFactory.h>
#include <processing/field/Calculus.h>
#include <processing/field/IsoSurface.h>
#include <processing/helper/GlobalThreadPool.h>
#include <storage/FormatArtemis.h>

extern Session* _current_session_;

namespace artemis {

void execute_script_file(Session* s, const Path& filename);

base::map<string, Path> PluginManager::plugin_classes;
Array<string> PluginManager::template_classes;
kaba::Package* PluginManager::package;


Path PluginManager::directory() {
	return package->directory;
	/*if (os::app::installed)
		return os::app::directory_static | "plugins";
	else
		return os::app::directory_static.parent() | "plugins";*/
}


void PluginManager::init() {
	package = kaba::default_context->get_package_by_name("artemis", "");

	import_kaba();
	find_plugins();
	find_templates();
}

Session* current_session() {
	return _current_session_;
}

base::result_void execute_void_function(kaba::Module* m, const string& name) {
	typedef void (*f_p)();
	if (auto f = (f_p)m->match_function(name, "void", {})) {
		f();
		return base::result_success();
	}
	return base::Error(format("could not find 'func %s()'", name));
}

dataflow::Node* graph_add_node_by_class(dataflow::Graph* g, const string& _class, const vec2& pos) {
	auto n = graph::create_node(current_session(), _class);
	n->pos = pos;
	g->add_node(n);
	return n;
}

dataflow::Graph* graph_group_nodes(dataflow::Graph* g, const Array<dataflow::Node*>& nodes) {
	base::set<dataflow::Node*> _nodes;
	for (auto n: nodes)
		_nodes.add(n);
	return g->group_nodes(_nodes);
}

void test_done() {
	msg_write("DONE");
	exit(0);
}

bool graph_connect(dataflow::Graph* g, dataflow::Node* source, int source_port, dataflow::Node* sink, int sink_port) {
	auto r = g->connect(source, source_port, sink, sink_port);
	if (!r)
		msg_error("connect failed: " + r.error().msg);
	return r.has_value();
}

void node_init(dataflow::Node* n, const string& name) {
	new(n) dataflow::Node(name);
}

template<class T>
class GenericVDeleter : public T {
public:
	void __delete__() override {
		((T*)this)->~T();
	}
};

data::ScalarType type_kaba_to_data(const kaba::Class* type) {
	if (type == kaba::common_types.f32)
		return data::ScalarType::Float32;
	if (type == kaba::common_types.f64)
		return data::ScalarType::Float64;
	return data::ScalarType::None;
}

// FIXME will fail for external bindings :(
const kaba::Class* type_data_to_kaba(data::ScalarType type) {
	if (type == data::ScalarType::Float32)
		return kaba::common_types.f32;
	if (type == data::ScalarType::Float64)
		return kaba::common_types.f64;
	return kaba::common_types.unknown;
}

data::ScalarField create_scalar_field(const data::RegularGrid& grid, const kaba::Class* type, data::SamplingMode mode) {
	return data::ScalarField(grid, type_kaba_to_data(type), mode);
}

data::VectorField create_vector_field(const data::RegularGrid& grid, const kaba::Class* type, data::SamplingMode mode) {
	return data::VectorField(grid, type_kaba_to_data(type), mode);
}

data::MultiField create_multi_component_field(const data::RegularGrid& grid, const kaba::Class* type, data::SamplingMode mode, int components) {
	return data::MultiField(grid, type_kaba_to_data(type), mode, components);
}

template<class T>
const kaba::Class* field_get_type(const T& field) {
	return type_data_to_kaba(field.type);
}

typedef float(f_f32_f32)(float);
Array<float> eval_f32_f32_list(f_f32_f32* f, const Array<float>& list) {
	Array<float> out;
	for (float x: list)
		out.add((*f)(x));
	return out;
}

typedef float(f_vec3_f32_f32)(const vec3&, float);
float eval_vec3_f32_f32(f_vec3_f32_f32* f, const vec3& p, float t) {
	return (*f)(p, t);
}

typedef vec3(f_vec3_f32_vec3)(const vec3&, float);
vec3 eval_vec3_f32_vec3(f_vec3_f32_vec3* f, const vec3& p, float t) {
	return (*f)(p, t);
}

typedef Array<float>(f_vec3_f32_f32_list)(const vec3&, float);
Array<float> eval_vec3_f32_f32_list(f_vec3_f32_f32_list* f, const vec3& p, float t) {
	return (*f)(p, t);
}

dataflow::Node* xxx_create_node(const string& name) {
	return graph::create_node(current_session(), name);
}

void publish_gfx_context(ygfx::Context* ctx) {
	ctx->make_current();
}

void thread_pool_run(int n, Callable<void(int)>& f, int cluster_size) {
	processing::pool::thread_pool->run(n, [&f] (int i) {
		f(i);
	}, cluster_size);
}

class SettingBaseWrapper: public dataflow::SettingBase {
public:
	void set_on_update(Callable<void()>& f) {
		on_update = [&f] { f(); };
	}
};

void PluginManager::export_kaba(kaba::IExporter* ext) {
	ext->package_info("artemis", "0.5");

	ext->link_func("current_session", &current_session);
	ext->link_func("create_session", &create_session);
	ext->link_func("load_artemis_file", &load_artemis_file);
	ext->link_func("save_artemis_file", &save_artemis_file);
	ext->link_func("execute_void_function", &execute_void_function);
	ext->link_func("plugin_directory", &PluginManager::directory);
	ext->link_func("publish_gfx_context", &publish_gfx_context);
	ext->link_func("eval_f32_f32_list", &eval_f32_f32_list);
	ext->link_func("eval_vec3_f32_f32", &eval_vec3_f32_f32);
	ext->link_func("eval_vec3_f32_vec3", &eval_vec3_f32_vec3);
	ext->link_func("eval_vec3_f32_f32_list", &eval_vec3_f32_f32_list);
	ext->link_func("iterate_simulation", &graph::iterate_simulation);
	ext->link_func("enumerate_nodes", &graph::enumerate_nodes);
	ext->link_func("port_type_match", &dataflow::port_type_match);
	ext->link_func("create_node", &xxx_create_node);
	ext->link_func("test_done", &test_done);
	ext->link_func("gradient_fw", &processing::gradient_fw);
	ext->link_func("gradient_bw", &processing::gradient_bw);
	ext->link_func("gradient_cn", &processing::gradient_cn);
	ext->link_func("gradient_nat", &processing::gradient_nat);
	ext->link_func("gradient_x", &processing::gradient_x);
	ext->link_func("divergence", &processing::divergence);
	ext->link_func("rotation_fw", &processing::rotation_fw);
	ext->link_func("rotation_bw", &processing::rotation_bw);
	ext->link_func("laplace", &processing::laplace);
	ext->link_func("hessian_x", &processing::hessian_x);
	ext->link_func("iso_surface", &processing::iso_surface);
	ext->link_func("run_parallel", &thread_pool_run);

	ext->declare_class_size("Field", sizeof(data::Field));
	ext->declare_class_element("Field.grid", &data::Field::grid);
	ext->declare_class_element("Field.sampling_mode", &data::Field::sampling_mode);
	ext->declare_class_element("Field.n", &data::Field::n);
	ext->declare_class_element("Field.stride", &data::Field::stride);
	ext->declare_class_element("Field.components", &data::Field::components);
	ext->declare_class_element("Field.buffer", &data::Field::buffer);
	ext->link_class_func("Field.__delete__", &kaba::generic_delete<data::Field>);
	ext->link_class_func("Field.raw", &data::Field::raw);
	ext->link_class_func("Field.type", &field_get_type<data::Field>);
	ext->link_class_func("Field.begin_edit_cpu", &data::Field::begin_edit_cpu);
	ext->link_class_func("Field.begin_edit_gpu", &data::Field::begin_edit_gpu);
	ext->link_class_func("Field.begin_read_cpu", &data::Field::begin_read_cpu);
	ext->link_class_func("Field.begin_read_gpu", &data::Field::begin_read_gpu);

	ext->declare_class_size("ScalarField", sizeof(data::ScalarField));
	ext->link_class_func("ScalarField.__init__", &kaba::generic_init<data::ScalarField>);
	ext->link_class_func("ScalarField.__delete__", &kaba::generic_delete<data::ScalarField>);
	ext->link_class_func("ScalarField.value", &data::ScalarField::value);
	ext->link_class_func("ScalarField.set", &data::ScalarField::set);
	ext->link_class_func("ScalarField._set", &data::ScalarField::_set);
	ext->link_class_func("ScalarField._value", &data::ScalarField::_value);
	ext->link_class_func("ScalarField.average", &data::ScalarField::average);
	ext->link_class_func("ScalarField.min", &data::ScalarField::min);
	ext->link_class_func("ScalarField.max", &data::ScalarField::max);
	ext->link_class_func("ScalarField.__assign__:ScalarField:ScalarField", &kaba::generic_assign<data::ScalarField>);
	ext->link_class_func("ScalarField.__assign__:ScalarField:f64", &kaba::generic_assign<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__add__:ScalarField:ScalarField", &kaba::generic_add<data::ScalarField>);
	ext->link_class_func("ScalarField.__add__:ScalarField:f64", &kaba::generic_add<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__iadd__:ScalarField:ScalarField", &kaba::generic_iadd<data::ScalarField>);
	ext->link_class_func("ScalarField.__iadd__:ScalarField:f64", &kaba::generic_iadd<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__sub__:ScalarField:ScalarField", &kaba::generic_sub<data::ScalarField>);
	ext->link_class_func("ScalarField.__sub__:ScalarField:f64", &kaba::generic_sub<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__isub__:ScalarField:ScalarField", &kaba::generic_isub<data::ScalarField>);
	ext->link_class_func("ScalarField.__isub__:ScalarField:f64", &kaba::generic_isub<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__mul__:ScalarField:ScalarField", &kaba::generic_mul<data::ScalarField>);
	ext->link_class_func("ScalarField.__mul__:ScalarField:f64", &kaba::generic_mul<data::ScalarField, double>);
	ext->link_class_func("ScalarField.__imul__:ScalarField:ScalarField", &kaba::generic_imul<data::ScalarField>);
	ext->link_class_func("ScalarField.__imul__:ScalarField:f64", &kaba::generic_imul<data::ScalarField, double>);
	ext->link_func("ScalarField.create", &create_scalar_field);

	ext->declare_class_size("VectorField", sizeof(data::VectorField));
	ext->link_class_func("VectorField.__init__", &kaba::generic_init<data::VectorField>);
	ext->link_class_func("VectorField.__delete__", &kaba::generic_delete<data::VectorField>);
	ext->link_class_func("VectorField.set", &data::VectorField::set32);
	ext->link_class_func("VectorField.value", &data::VectorField::value32);
	ext->link_class_func("VectorField._set", &data::VectorField::_set32);
	ext->link_class_func("VectorField._value", &data::VectorField::_value32);
	ext->link_class_func("VectorField.average", &data::VectorField::average32);
	ext->link_class_func("VectorField.length", &data::VectorField::length);
	ext->link_class_func("VectorField.type", &field_get_type<data::VectorField>);
	ext->link_class_func("VectorField.__assign__:VectorField:VectorField", &kaba::generic_assign<data::VectorField>);
	ext->link_class_func("VectorField.__assign__:VectorField:math.vec3", &kaba::generic_assign<data::VectorField, const vec3&>);
	ext->link_class_func("VectorField.__add__", &data::VectorField::operator+);
	ext->link_class_func("VectorField.__iadd__:VectorField:VectorField", &data::VectorField::operator+=);
	ext->link_class_func("VectorField.__iadd__:VectorField:math.vec3", &data::VectorField::iadd_single32);
	ext->link_class_func("VectorField.__sub__", &data::VectorField::operator-);
	ext->link_class_func("VectorField.__isub__:VectorField:VectorField", &data::VectorField::operator-=);
	ext->link_class_func("VectorField.__isub__:VectorField:math.vec3", &data::VectorField::isub_single32);
	ext->link_class_func("VectorField.__mul__", &data::VectorField::operator*);
	ext->link_class_func("VectorField.__imul__", &data::VectorField::operator*=);
	ext->link_class_func("VectorField.cwise_product", &data::VectorField::componentwise_product);
	ext->link_func("VectorField.create", &create_vector_field);
	ext->link_class_func("VectorField.split", &data::VectorField::split);
	ext->link_class_func("VectorField.get_component", &data::VectorField::get_component);
	ext->link_class_func("VectorField.set_component", &data::VectorField::set_component);
	ext->link_func("VectorField.merge", &data::VectorField::merge);

	ext->declare_class_size("MultiField", sizeof(data::MultiField));
	ext->link_class_func("MultiField.__init__", &kaba::generic_init<data::MultiField>);
	ext->link_class_func("MultiField.__delete__", &kaba::generic_delete<data::MultiField>);
	ext->link_class_func("MultiField.set", &data::MultiField::set);
	ext->link_class_func("MultiField.value", &data::MultiField::value);
	ext->link_class_func("MultiField.values", &data::MultiField::values);
	ext->link_class_func("MultiField._set", &data::MultiField::_set);
	ext->link_class_func("MultiField._value", &data::MultiField::_value);
	ext->link_class_func("MultiField.__assign__", &kaba::generic_assign<data::MultiField>);
	ext->link_class_func("MultiField.__add__", &data::MultiField::operator+);
	ext->link_class_func("MultiField.__iadd__", &data::MultiField::operator+=);
	ext->link_class_func("MultiField.__sub__", &data::MultiField::operator-);
	ext->link_class_func("MultiField.__isub__", &data::MultiField::operator-=);
	ext->link_class_func("MultiField.__mul__", &data::MultiField::operator*);
	ext->link_class_func("MultiField.__imul__", &data::MultiField::operator*=);
	ext->link_class_func("MultiField.get_component", &data::MultiField::get_component);
	ext->link_class_func("MultiField.cwise_product", &data::MultiField::componentwise_product);
	ext->link_func("MultiField.create", &create_multi_component_field);


	ext->declare_class_size("RegularGrid", sizeof(data::RegularGrid));
	ext->declare_class_element("RegularGrid.nx", &data::RegularGrid::nx);
	ext->declare_class_element("RegularGrid.ny", &data::RegularGrid::ny);
	ext->declare_class_element("RegularGrid.nz", &data::RegularGrid::nz);
	ext->declare_class_element("RegularGrid.dx", &data::RegularGrid::dx);
	ext->declare_class_element("RegularGrid.dy", &data::RegularGrid::dy);
	ext->declare_class_element("RegularGrid.dz", &data::RegularGrid::dz);
	ext->declare_class_element("RegularGrid.offset", &data::RegularGrid::offset);
	ext->link_class_func("RegularGrid.__init__", &kaba::generic_init<data::RegularGrid>);
	ext->link_class_func("RegularGrid.__eq__", &kaba::generic_equal<data::RegularGrid>);
	ext->link_class_func("RegularGrid.__neq__", &kaba::generic_not_equal<data::RegularGrid>);
	ext->link_class_func("RegularGrid.vertices", &data::RegularGrid::vertices);
	ext->link_class_func("RegularGrid.vertex", &data::RegularGrid::vertex);
	ext->link_class_func("RegularGrid.cell_centers", &data::RegularGrid::cell_centers);
	ext->link_class_func("RegularGrid.cell_center", &data::RegularGrid::cell_center);
	ext->link_class_func("RegularGrid.points", &data::RegularGrid::points);
	ext->link_class_func("RegularGrid.edges", &data::RegularGrid::edges);
	ext->link_class_func("RegularGrid.count", &data::RegularGrid::count);
	ext->link_class_func("RegularGrid.bounding_box", &data::RegularGrid::bounding_box);
	ext->link_class_func("RegularGrid.cell_index", &data::RegularGrid::cell_index);
	ext->link_class_func("RegularGrid.vertex_index", &data::RegularGrid::vertex_index);
	ext->link_class_func("RegularGrid.sample_index", &data::RegularGrid::sample_index);

	ext->declare_enum("GridType.NONE", data::GridType::None);
	ext->declare_enum("GridType.REGULAR", data::GridType::Regular);
	ext->declare_enum("GridType.UNSTRUCTURED", data::GridType::Unstructured);

	ext->declare_class_size("Grid", sizeof(data::Grid));
	ext->declare_class_element("Grid.type", &data::Grid::type);
	ext->declare_class_element("Grid.regular", &data::Grid::regular);
	ext->link_class_func("Grid.__init__", &kaba::generic_init<data::Grid>);
	ext->link_class_func("Grid.vertices", &data::Grid::vertices);
	ext->link_class_func("Grid.cell_centers", &data::Grid::cell_centers);
	ext->link_class_func("Grid.points", &data::Grid::points);
	ext->link_class_func("Grid.edges", &data::Grid::edges);
	ext->link_class_func("Grid.count", &data::Grid::count);
	ext->link_class_func("Grid.bounding_box", &data::Grid::bounding_box);

	ext->declare_class_size("Session", sizeof(Session));
	ext->declare_class_element("Session.graph", &Session::graph);
	ext->declare_class_element("Session.graph_con", &Session::data);
	ext->declare_class_element("Session.t", &Session::t);
	ext->declare_class_element("Session.dt", &Session::dt);
	ext->declare_class_element("Session.simulation_active", &Session::simulation_active);
	ext->declare_class_element("Session.simulation_update_dt", &Session::simulation_update_dt);
	ext->declare_class_element("Session.line_helper", &Session::line_helper);
	ext->declare_class_element("Session.ctx", &Session::ctx);
	ext->declare_class_element("Session.win", &Session::win);
	ext->declare_class_element("Session.promise_started", &Session::promise_started);
	ext->declare_class_element("Session.messages", &Session::messages);


	{
		dataflow::Node n("");
		ext->declare_class_size("Node", sizeof(dataflow::Node));
		ext->declare_class_element("Node.pos", &dataflow::Node::pos);
		ext->declare_class_element("Node.in_ports", &dataflow::Node::in_ports);
		ext->declare_class_element("Node.out_ports", &dataflow::Node::out_ports);
		ext->declare_class_element("Node.settings", &dataflow::Node::settings);
		ext->declare_class_element("Node.graph", &dataflow::Node::graph);
		ext->declare_class_element("Node.name", &dataflow::Node::name);
		ext->declare_class_element("Node.channel", &dataflow::Node::channel);
		ext->declare_class_element("Node._state", &dataflow::Node::state);
		ext->declare_class_element("Node.flags", &dataflow::Node::flags);
		ext->declare_class_element("Node.error_message", &dataflow::Node::error_message);
		ext->link_class_func("Node.__init__", &node_init);
		ext->link_class_func("Node.set", &dataflow::Node::set);
		ext->link_class_func("Node.process", &dataflow::Node::process);
		ext->link_class_func("Node.error", &dataflow::Node::error);
		ext->link_virtual("Node.__delete__", &GenericVDeleter<dataflow::Node>::__delete__, &n);
		ext->link_virtual("Node.additional_init", &dataflow::Node::additional_init, &n);
		ext->link_virtual("Node.on_process", &dataflow::Node::on_process, &n);
		ext->link_virtual("Node.create_panel", &dataflow::Node::create_panel, &n);
	}
	{
		ext->declare_class_size("GenericData", sizeof(dataflow::GenericData));
		ext->declare_class_element("GenericData.type", &dataflow::GenericData::type);
		ext->declare_class_element("GenericData.p", &dataflow::GenericData::p);
	}
	{
		ext->declare_class_size("InPortBase", sizeof(dataflow::InPortBase));
		ext->declare_class_element("InPortBase.owner", &dataflow::InPortBase::owner);
		ext->declare_class_element("InPortBase.name", &dataflow::InPortBase::name);
		ext->declare_class_element("InPortBase.flags", &dataflow::InPortBase::flags);
		ext->declare_class_element("InPortBase.type", &dataflow::InPortBase::type);
		ext->link_class_func("InPortBase.__init2__", &kaba::generic_init_ext<dataflow::InPortBase, dataflow::Node*, const string&, const kaba::Class*, dataflow::PortFlags>);
		ext->link_class_func("InPortBase.mutated", &dataflow::InPortBase::mutated);
		ext->link_class_func("InPortBase.generic_values", &dataflow::InPortBase::generic_values);
	}
	{
		ext->declare_class_size("OutPortBase", sizeof(dataflow::OutPortBase));
		ext->declare_class_element("OutPortBase.owner", &dataflow::OutPortBase::owner);
		ext->declare_class_element("OutPortBase.name", &dataflow::OutPortBase::name);
		ext->declare_class_element("OutPortBase.flags", &dataflow::OutPortBase::flags);
		ext->declare_class_element("OutPortBase.type", &dataflow::OutPortBase::type);
		ext->declare_class_element("OutPortBase.has_value", &dataflow::OutPortBase::has_value);
		ext->link_class_func("OutPortBase.__init2__", &kaba::generic_init_ext<dataflow::OutPortBase, dataflow::Node*, const string&, const kaba::Class*, void*, dataflow::PortFlags>);
		ext->link_class_func("OutPortBase.generic_set", &dataflow::OutPortBase::generic_set);
		ext->link_class_func("OutPortBase.mutated", &dataflow::OutPortBase::mutated);
	}

	ext->declare_class_size("SettingBase", sizeof(dataflow::SettingBase));
	ext->declare_class_element("SettingBase.name", &dataflow::SettingBase::name);
	ext->declare_class_element("SettingBase.type", &dataflow::SettingBase::type);
	ext->declare_class_element("SettingBase.owner", &dataflow::SettingBase::owner);
	ext->declare_class_element("SettingBase.options", &dataflow::SettingBase::options);
	ext->declare_class_element("SettingBase.generic_value_pointer", &dataflow::SettingBase::generic_value_pointer);
	ext->link_class_func("SettingBase.__init2__", &kaba::generic_init_ext<dataflow::SettingBase, dataflow::Node*, const string&, const kaba::Class*, void*, const string&>);
	ext->link_class_func("SettingBase.__delete__", &kaba::generic_delete<dataflow::SettingBase>);
	ext->link_class_func("SettingBase.generic_set", &dataflow::SettingBase::generic_set);
	ext->link_class_func("SettingBase.on_update", &SettingBaseWrapper::set_on_update);


	ext->declare_class_size("CableInfo", sizeof(dataflow::CableInfo));
	ext->declare_class_element("CableInfo.source", &dataflow::CableInfo::source);
	ext->declare_class_element("CableInfo.sink", &dataflow::CableInfo::sink);
	ext->link_class_func("CableInfo.sink_port_no", &dataflow::CableInfo::sink_port_no);
	ext->link_class_func("CableInfo.source_port_no", &dataflow::CableInfo::source_port_no);

	ext->declare_class_size("Graph", sizeof(dataflow::Graph));
	ext->declare_class_element("Graph.nodes", &dataflow::Graph::nodes);
	ext->link_class_func("Graph.cables", &dataflow::Graph::cables);
	ext->link_class_func("Graph.add_node", &graph_add_node_by_class);
	ext->link_class_func("Graph.connect", &graph_connect);
	ext->link_class_func("Graph.clear", &dataflow::Graph::clear);
	ext->link_class_func("Graph.iterate", &dataflow::Graph::iterate);
	ext->link_class_func("Graph.group_nodes", &graph_group_nodes);
	ext->link_class_func("Graph.reset_state", &dataflow::Graph::reset_state);

	ext->declare_class_size("GraphController", sizeof(graph::DataGraph));
	ext->link_class_func("GraphController.undoable", &graph::DataGraph::undoable);
	ext->link_class_func("GraphController.redoable", &graph::DataGraph::redoable);
	ext->link_class_func("GraphController.undo", &graph::DataGraph::undo);
	ext->link_class_func("GraphController.redo", &graph::DataGraph::redo);
	ext->link_class_func("GraphController.remove_nodes", &graph::DataGraph::remove_nodes);
	ext->link_class_func("GraphController.connect", &graph::DataGraph::connect);
	ext->link_class_func("GraphController.unconnect", &graph::DataGraph::unconnect);
	ext->link_class_func("GraphController.auto_connect", &graph::DataGraph::auto_connect);
	ext->link_class_func("GraphController.add_node", &graph::DataGraph::add_node);
	ext->link_class_func("GraphController.group_nodes", &graph::DataGraph::group_nodes);
	ext->link_class_func("GraphController.move_nodes", &graph::DataGraph::move_nodes);
	ext->link_class_func("GraphController.node_set_setting", &graph::DataGraph::node_set_setting);

	ext->declare_class_size("ColorMapFuture", sizeof(base::future<data::ColorMap>));
	ext->link_class_func("ColorMapFuture.__init__", &kaba::generic_init<kaba::KabaFuture<data::ColorMap>>);
	ext->link_class_func("ColorMapFuture.__delete__", &kaba::generic_delete<base::future<data::ColorMap>>);
	ext->link_class_func("ColorMapFuture.__assign__", &kaba::KabaFuture<data::ColorMap>::assign);
	ext->link_class_func("ColorMapFuture.then", &kaba::KabaFuture<data::ColorMap>::kaba_then);
	ext->link_class_func("ColorMapFuture.then_or_fail", &kaba::KabaFuture<data::ColorMap>::kaba_then_or_fail);

	ext->declare_class_size("ColorMapPromise", sizeof(base::promise<data::ColorMap>));
	ext->link_class_func("ColorMapPromise.__init__", &kaba::generic_init<base::promise<data::ColorMap>>);
	ext->link_class_func("ColorMapPromise.__delete__", &kaba::generic_delete<base::promise<data::ColorMap>>);
	ext->link_class_func("ColorMapPromise.call", &base::promise<data::ColorMap>::operator());
	ext->link_class_func("ColorMapPromise.fail", &base::promise<data::ColorMap>::fail);
	ext->link_class_func("ColorMapPromise.get_future", &base::promise<data::ColorMap>::get_future);
}

template<class C>
void import_component_class(shared<kaba::Module> m, const string &name) {
	for (auto c: m->classes())
		if (c->name == name) {
			dataflow::type_map.set(&typeid(C), c);
			return;
		}
	throw Exception(format("artemis.kaba: %s missing", name));
}

void PluginManager::import_kaba() {
	return;
	dataflow::link_basic_types();

	const auto dir = package->directory;

	auto m = kaba::default_context->deprecated__load_module_throw(dir | "artemis.kaba", false);
	auto mdata = kaba::default_context->deprecated__load_module_throw(dir | "data.kaba", false);
	auto mgrid = kaba::default_context->deprecated__load_module_throw(dir | "grid.kaba", false);
	auto mfields = kaba::default_context->deprecated__load_module_throw(dir | "fields.kaba", false);
	auto mgraph = kaba::default_context->deprecated__load_module_throw(dir | "graph.kaba", false);
	auto mrender = kaba::default_context->deprecated__load_module_throw(dir | "render.kaba", false);
	auto mplot = kaba::default_context->deprecated__load_module_throw(dir | "plot.kaba", false);
	import_component_class<data::Grid>(mgrid, "Grid");
	import_component_class<data::RegularGrid>(mgrid, "RegularGrid");
	import_component_class<data::ScalarField>(mfields, "ScalarField");
	import_component_class<data::VectorField>(mfields, "VectorField");
	import_component_class<data::MultiField>(mfields, "MultiField");
	import_component_class<data::SamplingMode>(mgrid, "SamplingMode");

	//import_component_class<data::ColorMap>(mdata, "ColorMap");
}

void PluginManager::find_plugins() {
	Path dir = directory() | "nodes";
	for (const auto& e: os::fs::search(dir, "*.kaba", "fr")) {
		string name = e.basename_no_ext();
		plugin_classes.set(name, dir | e);
	}
}

void* PluginManager::create_instance(const string& name) {
	for (const auto& [n, f] : plugin_classes)
		if (name == n) {
			auto r = kaba::default_context->load_module(f, kaba::CompilerFlags::None);
			if (r.has_value()) {
				auto m = r.value();
				for (const auto c: m->classes())
					if (c->name == name)
						return c->create_instance();
			} else {
				msg_error(r.error().msg);
			}
		}
	msg_error("NOT FOUND: " + name);
	return nullptr;
}

Path PluginManager::template_directory() {
	return os::app::directory_dynamic | "templates";
}


void PluginManager::find_templates() {
	os::fs::create_directory(template_directory());
	for (const auto& e: os::fs::search(template_directory(), "*.artemis", "f")) {
		string name = e.basename_no_ext();
		template_classes.add(name);
	}
}


}

