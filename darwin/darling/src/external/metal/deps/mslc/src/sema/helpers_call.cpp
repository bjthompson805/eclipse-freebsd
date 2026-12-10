#include "sema/emitter.h"

namespace mslc {

// A name, or an element of a local array of scalars: what a reference binds without question.
bool Emitter::isWholeVariable(const Expression& expression) const {
	const Expression* root = &expression;
	while (root->kind == ExpressionKind::Index) {
		root = root->left.get();
	}
	if (root->kind != ExpressionKind::Identifier) {
		return false;
	}
	if (root == &expression) {
		return true;
	}
	const Binding* binding = findBinding(*root);
	return binding && binding->pointeeMsl.arrayLength
		&& binding->pointeeMsl.vectorWidth <= 1 && binding->pointeeMsl.matrixColumns == 0
		&& binding->pointeeMsl.namedType.empty();
}

// A name, an element or a member of one, with nothing in it that evaluating twice would repeat.
bool Emitter::isPlainVariable(const Expression& expression) const {
	switch (expression.kind) {
		case ExpressionKind::Identifier: return true;
		case ExpressionKind::Member: return isPlainVariable(*expression.left);
		case ExpressionKind::Index:
			return isPlainVariable(*expression.left) && expression.arguments.size() == 1
				&& (expression.arguments[0]->kind == ExpressionKind::IntLiteral
					|| expression.arguments[0]->kind == ExpressionKind::Identifier);
		default: return false;
	}
}

Emitter::OverloadArgument Emitter::classifyArgument(const Expression& expression) {
	OverloadArgument argument;
	argument.expression = &expression;
	const bool place = (expression.kind == ExpressionKind::Identifier
		|| expression.kind == ExpressionKind::Index || expression.kind == ExpressionKind::Member)
		&& !isComputedValue(expression);
	argument.kind = place ? OverloadArgument::Kind::Variable : OverloadArgument::Kind::Value;
	if (expression.kind == ExpressionKind::Identifier) {
		if (const Binding* binding = findResourceBinding(expression.name, expression.fileScope)) {
			const bool array = binding->isPointer && binding->pointeeMsl.arrayLength
				&& (binding->storageClass == spirv::StorageClass::Function
					|| binding->storageClass == spirv::StorageClass::Workgroup)
				&& !binding->isAddress;
			if (binding->pointeeMsl.resource != ResourceKind::None) {
				argument.kind = OverloadArgument::Kind::Resource;
			} else if (array) {
				argument.kind = OverloadArgument::Kind::Array;
			}
			argument.binding = binding;
			argument.pointerLike = argument.kind == OverloadArgument::Kind::Variable
				&& (binding->pointeeMsl.isPointer || binding->pointeeMsl.arrayLength || binding->isBuffer
					|| binding->elementPointer);
		}
	} else if (expression.kind == ExpressionKind::Unary && expression.unaryOperator == UnaryOperator::AddressOf) {
		argument.pointerLike = true;
	}
	if (const Binding* aggregate = resourceAggregate(expression)) {
		argument.resourceStruct = aggregate->resourceStruct;
		return argument;
	}
	if (argument.kind == OverloadArgument::Kind::Variable) {
		const Expression& root = storeRoot(expression);
		const Binding* local = root.kind == ExpressionKind::Identifier && !root.fileScope
			? findResourceBinding(root.name) : nullptr;
		argument.inConstant = inConstantSpace(expression);
		argument.inThread = local && !local->isBuffer && local->bufferPointeeType == InvalidId
			&& local->storageClass == spirv::StorageClass::Function && !argument.inConstant;
		argument.changeable = argument.inThread && !local->readOnly;
	}
	return argument;
}

// How an argument of one type reaches a parameter, per the ranks above. A vector, a matrix or a
// struct converts to nothing else; an enum is an int that converts to no enum but its own.
Emitter::ConversionCost Emitter::conversionCost(const OverloadArgument& argument, const Parameter& parameter) {
	const Type& type = parameter.type;
	const auto exact = [](int qualification) { return ConversionCost { kExact, qualification }; };
	const ConversionCost none;

	// A struct of texture and sampler pointers binds a reference to (or a copy of) the same struct only.
	if (argument.resourceStruct || resourceStructOf(type)) {
		const bool same = argument.resourceStruct && !type.isPointer && !type.arrayLength
			&& argument.resourceStruct == _unit.findStruct(type.namedType)
			&& (!parameter.isReference || parameter.type.addressSpace == AddressSpace::Thread);
		return same ? exact(type.isConst ? 1 : 0) : none;
	}
	if (type.resource != ResourceKind::None) {
		const Binding* binding = argument.kind == OverloadArgument::Kind::Resource ? argument.binding : nullptr;
		return binding && sameResourceType(binding->pointeeMsl, type) ? exact(-1) : none;
	}
	if (type.isPointer || type.arrayLength) {
		const bool buffer = argument.buffer();
		if (buffer) {
			if (!type.isPointer || type.arrayLength || !type.innerArrayLengths.empty()
				|| argument.binding->pointeeMsl.addressSpace != type.addressSpace) {
				return none;
			}
			const Type& given = argument.binding->pointeeMsl;
			const bool canWrite = type.addressSpace == AddressSpace::Device && !type.isConst;
			return given.isAtomic != type.isAtomic || given.enumName != type.enumName
				|| (argument.binding->elementPointer
					? argument.binding->pointeeType != bufferParamTypes(type).first
					: argument.binding->bufferPointeeType != bufferParamTypes(type).second)
				|| (argument.binding->readOnly && canWrite)
				? none : exact(type.isConst && !argument.binding->readOnly ? 1 : 0);
		}
		if (argument.kind != OverloadArgument::Kind::Array) {
			if (argument.expression->kind == ExpressionKind::IntLiteral && argument.expression->intValue == 0) {
				throw CompileError("a literal 0 chooses among overloads one of which takes a pointer; the "
					"null pointer conversion is not lowered yet");
			}
			if (argument.pointerLike) {
				throw CompileError("a pointer argument other than a local array or a whole buffer (&x, a + n "
					"or a pointer into a buffer) chooses among overloads, which is not lowered yet");
			}
			return none;
		}
		// A local array reaches a pointer in its own address space: thread, or threadgroup for one in
		// Workgroup storage, and no other.
		const bool threadgroupArray = argument.binding->storageClass == spirv::StorageClass::Workgroup;
		if ((type.addressSpace == AddressSpace::Threadgroup) != threadgroupArray
			|| type.addressSpace == AddressSpace::Device || type.addressSpace == AddressSpace::Constant) {
			return none;
		}
		return !pointerFit(*argument.binding, type).matches
			|| (argument.binding->readOnly && !type.isConst)
			? none : exact(type.isConst && !argument.binding->readOnly ? 1 : 0);
	}
	if (argument.kind == OverloadArgument::Kind::Array || argument.kind == OverloadArgument::Kind::Resource
		|| argument.pointerLike) {
		if (declaredTypeOf(type) == _boolType) {
			throw CompileError("a pointer or array argument chooses among overloads one of which takes a bool; "
				"the pointer to bool conversion is not lowered yet");
		}
		return none;
	}

	const Id to = declaredTypeOf(type);
	const Id from = _builder.typeOf(argument.value);
	const bool enumArgument = argument.tag && !argument.tag->empty();
	if (parameter.isReference && type.addressSpace == AddressSpace::Constant) {
		// It binds a constant-space place of exactly its type, and nothing else (no conversion
		// makes a temporary in another address space).
		if (argument.kind == OverloadArgument::Kind::Variable && argument.inConstant
			&& isVectorComponent(*argument.expression)) {
			// Apple finds the candidate viable and then errors if it wins; dropping it here could
			// silently pick another overload.
			throw CompileError("an argument that is a component of a constant vector chooses among overloads "
				"one of which takes a constant reference; Apple binds it and errors, which is not modelled");
		}
		return argument.kind == OverloadArgument::Kind::Variable && argument.inConstant && from == to
			&& type.enumName == (argument.tag ? *argument.tag : std::string()) ? exact(1) : none;
	}
	if (enumArgument && from != _intType) {
		throw CompileError("an enum whose underlying type is not int chooses among overloads, which is not "
			"lowered yet (it promotes to its own type)");
	}
	if (parameter.isMutableReference()) {
		// A reference names its argument as it is: same type, a non-const local of this function.
		return argument.changeable && from == to
			&& type.enumName == (argument.tag ? *argument.tag : std::string()) ? exact(0) : none;
	}
	const int qualification = parameter.isReference ? 1 : -1;
	// A reference to thread memory cannot bind a variable of another address space.
	if (parameter.isReference && argument.kind == OverloadArgument::Kind::Variable && !argument.inThread
		&& from == to && type.enumName == (argument.tag ? *argument.tag : std::string())) {
		return none;
	}
	if (!type.enumName.empty()) {
		return enumArgument && *argument.tag == type.enumName ? exact(qualification) : none;
	}
	if (!enumArgument && from == to) {
		return exact(qualification);
	}
	// A struct read from a buffer has the buffer's layout, a type of its own: same-named is the same struct.
	if (!type.namedType.empty()) {
		const std::string* named = _types.structNameOf(from, nullptr);
		return named && *named == type.namedType
			&& !(parameter.isReference && argument.kind == OverloadArgument::Kind::Variable && !argument.inThread)
			? exact(qualification) : none;
	}
	const std::optional<ScalarKind> fromKind = _types.scalarKindOf(from);
	if (!fromKind) {
		return none;
	}
	if (enumArgument && *argument.tag == "metal::component") {
		return none;
	}
	if (_types.vectorWidth(to) > 1) {
		return _types.scalarKindOf(_types.componentOf(to)) ? ConversionCost { kSplat, -1 } : none;
	}
	const std::optional<ScalarKind> toKind = _types.scalarKindOf(to);
	if (!toKind) {
		return none;
	}
	const bool promotes = enumArgument || *fromKind == ScalarKind::Bool || *fromKind == ScalarKind::Char
		|| *fromKind == ScalarKind::UChar || *fromKind == ScalarKind::Short || *fromKind == ScalarKind::UShort;
	return { promotes && *toKind == ScalarKind::Int ? kPromotion : kConversion, -1 };
}

// An array parameter's own length is not part of its type (it decays), but the
// lengths inside it are: float m[2][3] takes an array of rows of three.
Emitter::PointerFit Emitter::pointerFit(const Binding& array, const Type& parameter) {
	PointerFit fit;
	fit.element = array.pointeeMsl;
	fit.element.dropOuterDimension();
	fit.shape = fit.element.innerArrayLengths;
	if (fit.element.arrayLength) {
		fit.shape.insert(fit.shape.begin(), *fit.element.arrayLength);
	}
	fit.element.arrayLength.reset();
	fit.element.innerArrayLengths.clear();
	fit.wanted = parameter;
	fit.wanted.isPointer = false;
	fit.wantedShape = fit.wanted.innerArrayLengths;
	fit.wanted.innerArrayLengths.clear();
	fit.matches = declaredTypeOf(fit.element) == declaredTypeOf(fit.wanted)
		&& fit.element.namedType == fit.wanted.namedType && fit.shape == fit.wantedShape;
	return fit;
}

// A call is an edge of the call graph. validateHelpers sees the edges whose callee a name
// identifies; the others are checked here, against the edges emitted so far.
void Emitter::noteCall(const FunctionDecl& callee) {
	_functionCallees[_helper ? _helper : _entryPoint].insert(&callee);
	if (!_helper) {
		return;
	}
	std::vector<const FunctionDecl*> pending { &callee };
	std::set<const FunctionDecl*> seen;
	while (!pending.empty()) {
		const FunctionDecl* at = pending.back();
		pending.pop_back();
		if (at == _helper) {
			throw CompileError("recursive call: \"" + _helper->name + "(" + parameterSignature(*_helper)
				+ ")\" reaches itself through \"" + callee.name + "(" + parameterSignature(callee)
				+ ")\"; SPIR-V for Vulkan forbids recursion (Apple's compiler accepts it)");
		}
		if (seen.insert(at).second) {
			const auto edges = _callEdges.find(at);
			if (edges != _callEdges.end()) {
				pending.insert(pending.end(), edges->second.begin(), edges->second.end());
			}
		}
	}
	_callEdges[_helper].insert(&callee);
}

bool Emitter::returnsVoid(const FunctionDecl& function) const {
	const Type& returned = returnTypeOf(function);
	return !returned.isAuto && returned.scalar == ScalarKind::Void && returned.namedType.empty();
}

// What a function returns: as declared, or for "auto f(...)" as its first return deduced it. A function
// whose return type is not deduced yet answers the auto placeholder.
const Type& Emitter::returnTypeOf(const FunctionDecl& function) const {
	if (function.returnType.isAuto) {
		if (const auto found = _deducedReturns.find(&function); found != _deducedReturns.end()) {
			return found->second;
		}
	}
	return function.returnType;
}

// "auto f(...)" returns the type of the value its first return gives, decayed ([dcl.spec.auto]): the body is
// emitted at the first call, inside the caller's, to learn it, and put after the caller's body. The caller's
// state of emission is set aside meanwhile and put back.
void Emitter::deduceReturnType(HelperFunction& helper) {
	const FunctionDecl& definition = *helper.definition;
	if (!_deducing.insert(&definition).second) {
		throw CompileError("\"" + definition.name + "\" is called in its own body before its return type is "
			"deduced");
	}

	struct Saved {
		std::map<std::string, Binding> bindings;
		std::map<std::string, Binding> fileScopeBound;
		FileScopeView::Stack views;
		std::vector<JumpTarget> jumps;
		bool terminated;
		Id block;
		uint32_t depth;
		const FunctionDecl* helper;
		Id pending;
		Id functionId;
		spirv::Section section;
		Id builderFunction;
	};
	Saved saved { std::move(_bindings), std::move(_fileScopeBound), std::move(_fileScopeViews),
		std::move(_jumpTargets), _terminated, _currentBlock, _controlDepth, _helper, _pendingObject, _functionId,
		_builder.section(), _builder.currentFunction() };
	_bindings.clear();
	_fileScopeBound.clear();
	_fileScopeViews.clear();
	_jumpTargets.clear();
	_pendingObject = InvalidId;
	const auto restore = [&] {
		_bindings = std::move(saved.bindings);
		_fileScopeBound = std::move(saved.fileScopeBound);
		_fileScopeViews = std::move(saved.views);
		_jumpTargets = std::move(saved.jumps);
		_terminated = saved.terminated;
		_currentBlock = saved.block;
		_controlDepth = saved.depth;
		_helper = saved.helper;
		_pendingObject = saved.pending;
		_functionId = saved.functionId;
		_builder.setSection(saved.section);
		_builder.setCurrentFunction(saved.builderFunction);
		--_nestedHelpers;
		_deducing.erase(&definition);
	};

	const size_t mark = _builder.functionsMark();
	++_nestedHelpers;
	try {
		emitHelper(helper);
	} catch (...) {
		restore();
		throw;
	}
	std::vector<spirv::Instruction> body = _builder.takeFunctionsFrom(mark);
	restore();

	// The function was emitted returning void; its header takes the deduced type now.
	helper.returnType = returnsVoid(definition) ? _voidType : declaredTypeOf(returnTypeOf(definition));
	std::vector<Id> signature { helper.returnType };
	signature.insert(signature.end(), helper.parameterTypes.begin(), helper.parameterTypes.end());
	signature.erase(std::remove(signature.begin() + 1, signature.end(), InvalidId), signature.end());
	const auto slot = _functionTypes.emplace(signature, InvalidId);
	if (slot.second) {
		slot.first->second = _builder.emitDecl(spirv::OpTypeFunction, signature);
	}
	helper.type = slot.first->second;
	if (body.empty() || body.front().opcode != spirv::OpFunction) {
		throw CompileError("internal: the function emitted to deduce the return type of \"" + definition.name
			+ "\" does not start with its header");
	}
	body.front().words[0] = helper.returnType;
	body.front().words[3] = helper.type;
	_builder.setType(body.front().words[1], helper.returnType);
	_deferredFunctions.insert(_deferredFunctions.end(), std::make_move_iterator(body.begin()),
		std::make_move_iterator(body.end()));
}

// The functions emitted while another's body was open, once no body is.
void Emitter::flushDeferredFunctions() {
	if (_nestedHelpers == 0 && !_deferredFunctions.empty()) {
		_builder.appendFunctions(std::move(_deferredFunctions));
		_deferredFunctions.clear();
	}
}

// The type an auto return type deduces from the value a return gives: a scalar, a vector, a matrix or a
// struct, decayed as C++ decays it. A packed vector stays packed (sizeof is Apple's 12 for a
// packed_float3); an enum, an array, a pointer or a resource is refused rather than deduced as something
// close to it.
Type Emitter::deducedTypeOf(const Expression& returned, Id value, const std::string& quoted) {
	const Id type = _builder.typeOf(value);
	const std::string refused = quoted + " is declared auto, and mslc does not deduce its return type from ";
	if (const auto tag = enumOf(returned); tag && !tag->empty()) {
		throw CompileError(refused + "an enum value");
	}
	Type deduced;
	if (const auto kind = _types.scalarKindOf(type)) {
		deduced.scalar = *kind;
	} else if (const Id component = _types.componentOf(type); component != InvalidId && _types.scalarKindOf(component)) {
		deduced.scalar = *_types.scalarKindOf(component);
		deduced.vectorWidth = _types.vectorWidth(type);
	} else if (const TypeTable::MatrixInfo* matrix = _types.matrixInfo(type)) {
		deduced.scalar = matrix->scalar;
		deduced.matrixColumns = matrix->columns;
		deduced.vectorWidth = matrix->rows;
	} else if (bool laidOut = false; const std::string* name = _types.structNameOf(type, &laidOut)) {
		deduced.namedType = *name;
	} else {
		throw CompileError(refused + "a value of this type (an array, a pointer or a resource)");
	}
	if (const std::optional<Type> written = sizeofExpressionType(returned); written && written->isPacked) {
		deduced.isPacked = true;
	}
	return deduced;
}

// A texture or sampler parameter is a pointer to the UniformConstant variable
// the caller's own parameter or sampler is, because Vulkan SPIR-V passes an
// opaque object by reference. Any other parameter is the value it names.
Id Emitter::helperParameterType(const Type& type) {
	if (type.resource == ResourceKind::None) {
		return declaredTypeOf(type);
	}

	return _types.pointer(spirv::StorageClass::UniformConstant, resourcePointee(type));
}

Id Emitter::resourcePointee(const Type& type) {
	if (type.isStorageTexture()) {
		return _types.storageImage(type.resource, type.textureAccess, textureSampledKind(type.scalar));
	}
	return type.isTexture() ? _types.image(type.isFetchedCube() ? ResourceKind::Texture2DArray : type.resource,
		textureSampledKind(type.scalar), type.isDepth, type.isMultisampled) : _types.samplerType();
}

// The variable behind a texture or sampler argument: it has to be a name for a
// texture or sampler of the same kind as the parameter, since there is no
// other way to hold one, and Apple finds no function for any other call.
Id Emitter::resourceArgument(const Expression& argument, const Parameter& parameter,
	const std::string& function) {
	const std::string what = "the argument for parameter \"" + parameter.name + "\" of \"" + function + "\"";
	const std::optional<ResolvedResource> resolved = resourceOf(argument);
	if (!resolved) {
		throw CompileError(what + " has to name a texture or sampler parameter, a sampler declared "
			"in the shader, or a texture or sampler parameter of the calling helper (or its address, for a "
			"pointer parameter)");
	}
	const Binding* binding = &resolved->binding;
	const Type& wanted = parameter.type;
	const std::string spelled = argument.kind == ExpressionKind::Identifier ? "\"" + argument.name + "\""
		: std::string("that argument");
	if (binding->embeddedSampler && (wanted.isPointer || parameter.isReference) && !wanted.isConst) {
		throw CompileError(what + " is a constexpr sampler, which is const, and parameter \"" + parameter.name
			+ "\" is a pointer or reference that is not to const");
	}
	if (!sameResourceType(binding->pointeeMsl, wanted) || resolved->pointer != wanted.isPointer) {
		throw CompileError(what + " is " + spelled + ", which is not a " + typeName(wanted)
			+ (resolved->pointer != wanted.isPointer ? (wanted.isPointer ? " pointer" : "") : ""));
	}

	// The helper samples with an implicit lod, which Vulkan refuses through an
	// unnormalized sampler, and the helper is one function whatever it is given.
	if (binding->unnormalizedSampler) {
		throw CompileError(what + " is a coord::pixel sampler, which a helper function does not take: "
			"Vulkan forbids an implicit-lod lookup through it");
	}

	return binding->id;
}

// The array a pointer parameter is bound to inside the helper: the caller's array of
// the given length, of elements the parameter points at.
Type boundArray(const Type& parameter, uint32_t length) {
	Type array = parameter;
	array.isPointer = false;
	array.addressSpace = AddressSpace::None;
	array.arrayLength = length;
	return array;
}

// The id the function is called by in the scope being emitted, with its type
// declared and its body queued the first time. A function this unit only
// declares is one id for the whole module, so it is declared once.
Id Emitter::helperFunctionId(HelperFunction& helper) {
	const FunctionDecl& definition = *helper.definition;
	// "auto f(...)": emitted here, at its first call, to learn what it returns.
	const bool deduce = returnTypeOf(definition).isAuto;
	if (deduce && !definition.body) {
		throw CompileError("\"" + definition.name + "\" is declared auto with no body here, so there is no "
			"return to deduce its type from");
	}
	if (deduce && _deducing.count(&definition)) {
		throw CompileError("\"" + definition.name + "\" is called in its own body before its return type is "
			"deduced");
	}
	if (helper.type == InvalidId) {
		helper.returnType = deduce || returnsVoid(definition) ? _voidType : declaredTypeOf(returnTypeOf(definition));
		std::vector<Id> signature { helper.returnType };
		for (size_t i = 0; i < definition.parameters.size(); ++i) {
			const Parameter& parameter = definition.parameters[i];
			if ((i < helper.threadgroupVariables.size() && helper.threadgroupVariables[i] != InvalidId)
				|| (i < helper.resourceStructs.size() && helper.resourceStructs[i])) {
				helper.parameterTypes.push_back(InvalidId);
				continue;
			}
			if (resourceStructOf(parameter.type)) {
				throw CompileError("parameter \"" + parameter.name + "\" of \"" + definition.name + "\" is a struct of "
					"texture and sampler pointers, which a function takes only from a call that names one (it is "
					"emitted once per set of descriptors), so \"" + definition.name + "\" is not lowered here");
			}
			if (parameter.type.resource != ResourceKind::None) {
				helper.parameterTypes.push_back(helperParameterType(parameter.type));
			} else if (parameter.type.isPointer
				&& (parameter.type.addressSpace == AddressSpace::Device
					|| parameter.type.addressSpace == AddressSpace::Constant)) {
				// The parameter is a pointer to one element, so p[i] is a byte step
				// from the argument's element 0 or n.
				helper.parameterTypes.push_back(_types.pointer(
					spirv::StorageClass::PhysicalStorageBuffer, bufferParamTypes(parameter.type).first));
			} else {
				helper.parameterTypes.push_back(parameter.type.isPointer
					? _types.pointer(spirv::StorageClass::Function,
						arrayTypeOf(boundArray(parameter.type, helper.arrayLengths[i])))
					: parameter.isMutableReference()
					? _types.pointer(spirv::StorageClass::Function, declaredTypeOf(parameter.type))
					: helperParameterType(parameter.type));
			}
			signature.push_back(helper.parameterTypes.back());
		}

		// One OpTypeFunction per distinct signature: a duplicate fails validation.
		const auto slot = _functionTypes.emplace(signature, InvalidId);
		if (slot.second) {
			slot.first->second = _builder.emitDecl(spirv::OpTypeFunction, signature);
		}

		helper.type = slot.first->second;
	}

	const auto slot = helper.ids.emplace(helperScope(helper), InvalidId);
	if (slot.second) {
		slot.first->second = _builder.nextId();
		if (deduce) {
			const Id id = slot.first->second;
			deduceReturnType(helper);
			return id;
		}
		_helperQueue.push_back(&helper);
	}

	return slot.first->second;
}

// A helper with a body is emitted once per stage that reaches it, or once per entry point
// when it names a file-scope sampler or declares a constexpr one, which is that entry point's own variable. One the unit
// only declares, and one a library exports, belong to no stage.
std::pair<Stage, const FunctionDecl*> Emitter::helperScope(const HelperFunction& helper) const {
	if (!helper.definition->body) {
		return { Stage::None, nullptr };
	}
	return { _entryPoint->stage, _samplerDependent.count(helper.definition) ? _entryPoint : nullptr };
}

// Arguments are evaluated left to right and converted to the parameter types.
// Resource arguments retain their caller's identity, including writes.
Id Emitter::emitHelperCall(const Expression& call, HelperFunction& generic, const Expression* receiver,
	const std::vector<Id>& prepared) {
	const FunctionDecl& definition = *generic.definition;
	noteCall(definition);
	if (definition.returnsReference) {
		_referenceCalls.insert(&call);
	}
	// The scan before emission does not follow argument-dependent lookup or template instances, so a
	// caller it did not mark would share one body between entry points and call the first one's sampler. With
	// one entry point there is no other to share it with.
	if (_helper && _entryPoints.size() > 1 && _samplerDependent.count(&definition)
		&& !_samplerDependent.count(_helper)) {
		throw CompileError("\"" + _helper->name + "\" reaches \"" + definition.name + "\", which names a "
			"file-scope sampler or declares a constexpr one, only through argument-dependent lookup or a template instance; pass the sampler "
			"as a parameter or call it by a qualified name");
	}
	std::vector<Id> arrays(definition.parameters.size(), InvalidId);
	HelperFunction& helper = pointerSpecialisation(call, generic, receiver ? 1 : 0, arrays);

	std::vector<uint32_t> operands { helperFunctionId(helper) };
	std::vector<std::pair<Id, Id>> copyOuts;
	std::vector<std::optional<StdlibOperand>> argumentOperands(call.arguments.size());
	const auto stdlibArgumentOperand = [&](Id type) -> std::optional<StdlibOperand> {
		const uint32_t width = _types.vectorWidth(type);
		if (const auto scalar = _types.scalarKindOf(width > 1 ? _types.componentOf(type) : type)) {
			return StdlibOperand{*scalar, width};
		}
		return std::nullopt;
	};
	const size_t first = receiver ? 1 : 0;
	rejectAliasedReferenceArguments(call, definition, first);
	if (first) {
		if (!validMemberReceiver(definition, *receiver)) {
			throw CompileError(definition.parameters[0].type.addressSpace == AddressSpace::Constant
				? "the member function \"" + definition.name + "\" is marked constant, and the object is not in the constant address space"
				: "the member function \"" + definition.name + "\" is called on an object in device, constant or threadgroup memory, "
					"which Apple rejects (mark it constant, or copy the object to a local first)");
		}
		const Id object = _pendingObject != InvalidId ? _pendingObject : emitExpression(*receiver);
		_pendingObject = InvalidId;
		operands.push_back(convertImplicit(object, helper.parameterTypes[0]));
	}
	for (size_t i = 0; i < call.arguments.size(); ++i) {
		const Parameter& parameter = definition.parameters[first + i];
		if (first + i < helper.resourceStructs.size() && helper.resourceStructs[first + i]) {
			continue;
		}
		if (parameter.type.resource != ResourceKind::None) {
			operands.push_back(resourceArgument(*call.arguments[i], parameter, definition.name));
			continue;
		}

		if (parameter.type.isPointer) {
			if (helper.parameterTypes[first + i] != InvalidId) {
				operands.push_back(arrays[first + i]);
			}
			continue;
		}

		if (parameter.isReference && parameter.type.addressSpace == AddressSpace::Constant) {
			const Id value = constantReferenceArgument(*call.arguments[i], parameter, definition.name, i + 1,
				prepared.empty() ? InvalidId : prepared[i]);
			if (parameter.type.enumName.empty()) {
				argumentOperands[i] = stdlibArgumentOperand(_builder.typeOf(value));
			}
			operands.push_back(convertImplicit(value, helper.parameterTypes[first + i]));
			continue;
		}

		if (parameter.isMutableReference()) {
			operands.push_back(referenceArgument(*call.arguments[i], parameter, definition.name, i + 1, copyOuts));
			// An enum-typed parameter is an exact match for an enum argument, which beats the
			// int promotion a library signature would need; leaving no operand reads as no
			// match, same as any other type the library's signatures do not model.
			if (parameter.type.enumName.empty()) {
				argumentOperands[i] = stdlibArgumentOperand(valueTypeAt(operands.back()));
			}
			continue;
		}

		requireEnumValue(parameter.type.enumName, *call.arguments[i],
			"argument " + std::to_string(i + 1) + " of the call to \"" + definition.name + "\"");
		const Id value = prepared.empty() ? emitExpression(*call.arguments[i]) : prepared[i];
		if (parameter.type.enumName.empty()) {
			argumentOperands[i] = stdlibArgumentOperand(_builder.typeOf(value));
		}
		try {
			operands.push_back(convertImplicit(value, helper.parameterTypes[first + i]));
		} catch (const CompileError& error) {
			throw CompileError("argument " + std::to_string(i + 1) + " of the call to \""
				+ definition.name + "\" cannot be converted to the parameter type "
				+ typeName(definition.parameters[first + i].type) + ": " + error.what());
		}
	}

	// The standard library's overloads compete with this function where its names are
	// visible beside it. Where its parameters are one of theirs, Apple never calls it
	// alone (ambiguous, or another library overload wins); where the arguments are exactly
	// one of theirs, that one wins or ties.
	std::set<std::string> stdlibBeside = call.left->stdlibBeside;
	if (!receiver && definition.name.compare(0, stdlibPrefix.size(), stdlibPrefix) == 0 && !isMemberName(definition.name)) {
		stdlibBeside.insert(definition.name.substr(stdlibPrefix.size()));
	}
	if (!stdlibBeside.empty()) {
		std::vector<std::optional<StdlibOperand>> parameterOperands;
		for (const Parameter& parameter: definition.parameters) {
			parameterOperands.push_back(stdlibOperand(parameter));
		}
		for (const std::string& stdlibName: stdlibBeside) {
			if (isStdlibSignature(stdlibName, parameterOperands) || isStdlibSignature(stdlibName, argumentOperands)) {
				throw CompileError("the call to \"" + definition.name + "\" also matches the standard library's \""
					+ stdlibName + "\", which is visible beside it; Apple resolves the two by overload, which mslc "
					"does not model");
			}
		}
	}

	const Id result = _builder.emitTyped(spirv::OpFunctionCall, helper.returnType, operands);
	for (const auto& [place, temporary]: copyOuts) {
		const Id type = valueTypeAt(place);
		_builder.emit(spirv::OpStore, { place, loadFrom(temporary, type) });
	}
	return result;
}

// A device or constant pointer argument is a pointer to one element the
// helper can index: a whole buffer named by an entry point's parameter or by
// the calling helper's own pointer parameter, &b[i], or pointer arithmetic
// p + n, n + p and p - n over one of those. Pointer values copied, compared
// or kept in a local, and pointers to members (&b[i].m), are not names the
// helper's parameter can hold, so each is refused.
Id Emitter::bufferPointerArgument(const Expression& argument, const Parameter& parameter,
	const std::string& what) {
	const std::string space = addressSpaceName(parameter.type.addressSpace);
	// The buffer the pointer is taken from, and how far into it the element
	// sits: a bare name with no offset, an &b[i] address, or an arithmetic
	// step over one of those.
	const Binding* root = nullptr;
	const Expression* offset = nullptr;
	bool negate = false;
	const std::function<bool(const Expression&)> isPointerForm =
		[&](const Expression& expression) {
		if (expression.kind == ExpressionKind::Identifier) {
			if (expression.fileScope) {
				return false;
			}
			const auto binding = _bindings.find(expression.name);
			return binding != _bindings.end()
				&& (binding->second.elementPointer
					|| (binding->second.isPointer && binding->second.isBuffer
						&& binding->second.bufferPointeeType != InvalidId));
		}
		if (expression.kind == ExpressionKind::Unary
			&& expression.unaryOperator == UnaryOperator::AddressOf) {
			const Expression& element = *expression.left;
			return element.kind == ExpressionKind::Index && !element.isDereference
				&& element.left->kind == ExpressionKind::Identifier
				&& element.arguments.size() == 1
				&& isPointerForm(*element.left);
		}
		if (expression.kind == ExpressionKind::Binary
			&& (expression.binaryOperator == BinaryOperator::Add
				|| expression.binaryOperator == BinaryOperator::Subtract)) {
			return (isPointerForm(*expression.left) && !isPointerForm(*expression.right))
				|| (expression.binaryOperator == BinaryOperator::Add
					&& isPointerForm(*expression.right) && !isPointerForm(*expression.left));
		}
		return false;
	};
	std::function<void(const Expression&)> resolve = [&](const Expression& expression) {
		if (expression.kind == ExpressionKind::Identifier) {
			if (expression.fileScope) {
				// A file-scope object is a constant, a sampler or a struct, never a
				// buffer; without this a "::data" spelled past a kernel buffer of the
				// same name would silently bind the buffer, because this path never
				// calls emitExpression's file-scope correction.
				throw CompileError(what + " is \"" + expression.name + "\", which names a "
					+ "file-scope object, and a file-scope object is not a buffer; parameter \""
					+ parameter.name + "\" is a pointer in the " + space + " address space "
					+ "and takes one");
			}
			const auto binding = _bindings.find(expression.name);
			if (binding == _bindings.end()) {
				throw CompileError(what + " is \"" + expression.name + "\", which is not a "
					+ "buffer or a pointer; parameter \"" + parameter.name + "\" is a pointer "
					+ "in the " + space + " address space and takes one");
			}
			if (binding->second.elementPointer) {
				// A pointer parameter of the calling helper, already at an element.
				root = &binding->second;
				return;
			}
			if (!binding->second.isPointer || !binding->second.isBuffer
				|| binding->second.bufferPointeeType == InvalidId) {
				throw CompileError(what + " is \"" + expression.name + "\", which is not a buffer; "
					+ "parameter \"" + parameter.name + "\" is a pointer in the " + space
					+ " address space and takes one");
			}
			root = &binding->second;
			return;
		}
		if (expression.kind == ExpressionKind::Unary
			&& expression.unaryOperator == UnaryOperator::AddressOf) {
			// &b[i]: the address of one element of a whole buffer. A pointer to a
			// member (&b[i].m) has no stride of its own to walk later, and &p on a
			// pointer is a pointer to a pointer, so neither is lowered.
			const Expression& element = *expression.left;
			if (element.kind != ExpressionKind::Index || element.isDereference
				|| element.left->kind != ExpressionKind::Identifier
				|| element.arguments.size() != 1) {
				throw CompileError(what + " is & of something that is not a whole buffer or one "
					+ "of its elements; &b[i] is the form a pointer argument takes, and &b[i].m "
					+ "is not lowered yet");
			}
			resolve(*element.left);
			if (offset) {
				throw CompileError(what + " is & of an element of something that is already an "
					+ "addressed element, which is not lowered yet");
			}
			offset = element.arguments[0].get();
			return;
		}
		if (expression.kind == ExpressionKind::Binary
			&& (expression.binaryOperator == BinaryOperator::Add
				|| expression.binaryOperator == BinaryOperator::Subtract)) {
			// p + n, n + p and p - n: a step from a pointer the forms above name.
			if (!isPointerForm(*expression.left) && !isPointerForm(*expression.right)) {
				throw CompileError(what + " is arithmetic on a pointer mslc does not lower; "
					+ "a pointer plus or minus an integer is the form that is lowered");
			}
			const bool leftIsPointer = isPointerForm(*expression.left);
			const Expression* pointerSide = leftIsPointer
				? expression.left.get() : expression.right.get();
			const Expression* integerSide = leftIsPointer
				? expression.right.get() : expression.left.get();
			if (!leftIsPointer
				&& expression.binaryOperator != BinaryOperator::Add) {
				throw CompileError(what + " subtracts a pointer from an integer, which is not "
					+ "lowered; p - n is the form that is lowered");
			}
			negate = expression.binaryOperator == BinaryOperator::Subtract;
			resolve(*pointerSide);
			if (offset) {
				throw CompileError(what + " steps a pointer that is already at an element of a "
					+ "buffer, which is not lowered yet; step from &b[0] or the buffer itself");
			}
			offset = integerSide;
			return;
		}
		throw CompileError(what + " is not a form that names a buffer or one of its elements; "
			+ "a whole buffer, &b[i] or p + n is what a pointer parameter takes");
	};
	resolve(argument);

	if (root->pointeeMsl.addressSpace != parameter.type.addressSpace) {
		throw CompileError(what + " is in the "
			+ addressSpaceName(root->pointeeMsl.addressSpace) + " address space, but "
			+ "parameter \"" + parameter.name + "\" takes a pointer in the " + space
			+ " one, and Metal does not convert between address spaces");
	}
	// The pointee has to be the type the parameter names, as the source spells it
	// and as it is laid out: an atomic_uint buffer and a uint one share a block
	// struct, an enum and its underlying type share the scalar, and a float3
	// buffer and a packed_float3 one share a vector type but stride 16 and 12.
	// Ordinary loads and stores through the parameter would read or write the
	// wrong thing, so only a difference in const qualification is allowed.
	const Type& given = root->pointeeMsl;
	if (given.isAtomic != parameter.type.isAtomic || given.enumName != parameter.type.enumName
		|| (root->elementPointer
			? root->pointeeType != bufferParamTypes(parameter.type).first
			: root->bufferPointeeType != bufferParamTypes(parameter.type).second)) {
		throw CompileError(what + " is a buffer of " + typeName(given) + ", and parameter \""
			+ parameter.name + "\" points at " + typeName(parameter.type)
			+ ", which is not the same element type");
	}
	// A constant-space pointer can never write, so a read-only buffer binds it;
	// only a device pointer that is not const could change a const buffer.
	const bool canWrite = parameter.type.addressSpace == AddressSpace::Device
		&& !parameter.type.isConst;
	if (root->readOnly && canWrite) {
		throw CompileError(what + " is const, and parameter \"" + parameter.name
			+ "\" is a pointer that can change it");
	}

	// The value: a pointer to the element the helper starts at. A pointer
	// parameter of the calling helper is the value itself; a whole buffer's
	// pointer is stepped to element 0 of its runtime array, and &b[i] and
	// p + n step it further, in bytes.
	if (root->elementPointer && !offset) {
		return root->id;
	}
	const bool packed = root->pointeeMsl.isPacked;
	const bool bytes = _types.isBool(root->pointeeType);
	const Id pointee = packed
		? _types.packedStorage(root->pointeeMsl.scalar, root->pointeeMsl.vectorWidth)
		: bytes ? _types.boolStorage(root->pointeeType) : root->pointeeType;
	Id stepped = root->elementPointer
		? root->id
		: _builder.emitTyped(spirv::OpAccessChain,
			_types.pointer(spirv::StorageClass::PhysicalStorageBuffer, pointee),
			{ bufferBase(*root), constantU32(0), constantU32(0) });
	if (offset) {
		stepped = elementStep(stepped, *offset, pointee,
			_types.blockStride(root->pointeeType, packed), negate);
	}
	if (packed) {
		return packedVectorAddress(stepped, root->pointeeType);
	}
	if (bytes) {
		return boolAddress(stepped, root->pointeeType);
	}
	return stepped;
}

// A thread pointer parameter takes a local array of its element type. Vulkan
// without VariablePointers cannot index a pointer to an element by a run-time
// value, so the helper is emitted once per list of array lengths and its
// parameter is a pointer to the whole array, which p[i] indexes with an access
// chain. The helper then reads and writes the caller's own storage. Apple also
// takes &x, a + 1 and a pointer reassigned in the body; none of those is an
// array the helper can name, so each is refused.
Emitter::HelperFunction& Emitter::pointerSpecialisation(const Expression& call, HelperFunction& generic,
	size_t first, std::vector<Id>& arrays) {
	const FunctionDecl& definition = *generic.definition;
	std::vector<uint32_t> lengths(definition.parameters.size(), 0);
	std::vector<Id> variables(definition.parameters.size(), InvalidId);
	std::vector<std::shared_ptr<Binding>> resourceStructs(definition.parameters.size());
	std::vector<Id> resourceLeaves;
	bool any = false;
	for (size_t i = 0; i < call.arguments.size(); ++i) {
		const Parameter& parameter = definition.parameters[first + i];
		if (const StructDecl* resources = resourceStructOf(parameter.type)) {
			const std::string what = "argument " + std::to_string(i + 1) + " of the call to \"" + definition.name
				+ "\"";
			if (parameter.isReference && parameter.type.addressSpace == AddressSpace::Constant) {
				throw CompileError(what + ": parameter \"" + parameter.name + "\" is a constant reference to a "
					"struct of texture and sampler pointers, which is not lowered; take it by thread reference");
			}
			const Binding* aggregate = resourceAggregate(*call.arguments[i]);
			if (!aggregate || aggregate->resourceStruct != resources) {
				throw CompileError(what + " has to name a " + resources->name + " (a local, a member of one, or "
					"a parameter of the calling function)");
			}
			resourceStructLeaves(*aggregate, "", resourceLeaves, what);
			resourceLeaves.push_back(InvalidId);
			auto snapshot = std::make_shared<Binding>(*aggregate);
			snapshot->resourceParameter = true;
			resourceStructs[first + i] = snapshot;
			any = true;
			continue;
		}
		if (!parameter.type.isPointer || parameter.type.resource != ResourceKind::None) {
			continue;
		}
		any = true;

		const std::string what = "argument " + std::to_string(i + 1) + " of the call to \""
			+ definition.name + "\"";
		const Expression& argument = *call.arguments[i];

		// A device or constant pointer takes a whole buffer: an entry point's
		// own buffer parameter, or the pointer parameter of the calling helper.
		if (parameter.type.addressSpace == AddressSpace::Device
			|| parameter.type.addressSpace == AddressSpace::Constant) {
			arrays[first + i] = bufferPointerArgument(argument, parameter, what);
			continue;
		}

		// A threadgroup pointer takes a threadgroup local array in the same way, in Workgroup storage.
		const bool threadgroup = parameter.type.addressSpace == AddressSpace::Threadgroup;
		const spirv::StorageClassValue storage = threadgroup
			? spirv::StorageClass::Workgroup : spirv::StorageClass::Function;
		const Binding* binding = findBinding(argument);
		if (!binding || !binding->isPointer || !binding->pointeeMsl.arrayLength
			|| binding->storageClass != storage || binding->isAddress) {
			throw CompileError(what + " has to name a " + (threadgroup ? "threadgroup " : "") + "local array "
				"(or a pointer parameter of the calling helper), since parameter \"" + parameter.name
				+ "\" is a " + (threadgroup ? "threadgroup " : "") + "pointer to its elements; &x, a + n and "
				"pointers into a buffer are not lowered yet");
		}
		// A kernel's [[threadgroup(n)]] argument is sized when the pipeline is made, so no helper
		// specialised on a length can take it.
		if (*binding->pointeeMsl.arrayLength == UINT32_MAX) {
			throw CompileError(what + " is a threadgroup argument of the kernel, whose length the pipeline "
				"sets, and a threadgroup pointer parameter takes only a threadgroup local array yet");
		}

		const PointerFit fit = pointerFit(*binding, parameter.type);
		const Type& element = fit.element;
		const Type& wanted = fit.wanted;
		const std::vector<uint32_t>& shape = fit.shape;
		const std::vector<uint32_t>& wantedShape = fit.wantedShape;
		if (!fit.matches) {
			const auto spelled = [&](const Type& base, const std::vector<uint32_t>& lengths) {
				std::string name = typeName(base);
				for (const uint32_t length: lengths) { name += "[" + std::to_string(length) + "]"; }
				return name;
			};
			throw CompileError(what + " is an array of " + spelled(element, shape) + ", and parameter \""
				+ parameter.name + "\" points at " + spelled(wanted, wantedShape));
		}
		if (binding->readOnly && !parameter.type.isConst) {
			throw CompileError(what + " is const, and parameter \"" + parameter.name
				+ "\" is a pointer that can change it");
		}

		lengths[first + i] = *binding->pointeeMsl.arrayLength;
		arrays[first + i] = binding->id;
		if (threadgroup) {
			variables[first + i] = binding->id;
		}
	}

	if (!any) {
		return generic;
	}

	std::vector<uint32_t> key = lengths;
	key.insert(key.end(), variables.begin(), variables.end());
	key.insert(key.end(), resourceLeaves.begin(), resourceLeaves.end());
	const auto slot = _pointerSpecialisations.emplace(std::make_pair(generic.definition, key), generic);
	if (slot.second) {
		slot.first->second.arrayLengths = lengths;
		slot.first->second.threadgroupVariables = variables;
		slot.first->second.resourceStructs = resourceStructs;
	}
	return slot.first->second;
}

// An element, a member, or a reference local bound to one is passed through a
// temporary copied back after the call, so a second reference argument naming
// the same storage would have its write overwritten by the stale copy. Two
// bare variables are the same pointer and alias as C++ does.
void Emitter::rejectAliasedReferenceArguments(const Expression& call, const FunctionDecl& definition,
	size_t first) {
	struct Passed { const Expression* rootExpr; std::string root; bool temporary; std::vector<AccessStep> steps; };
	std::vector<Passed> passed;
	for (size_t i = 0; i < call.arguments.size(); ++i) {
		if (!definition.parameters[first + i].isMutableReference()) {
			continue;
		}
		const Expression& argument = *call.arguments[i];
		if (argument.kind != ExpressionKind::Identifier && argument.kind != ExpressionKind::Index
			&& argument.kind != ExpressionKind::Member) {
			continue;
		}
		const Expression& root = storeRoot(argument);
		if (root.kind != ExpressionKind::Identifier || isComputedValue(argument)) {
			continue;
		}
		const Binding* bound = findBinding(root);
		std::string rootName;
		std::vector<AccessStep> steps;
		accessChain(argument, rootName, steps);
		passed.push_back({ &root, root.name, argument.kind != ExpressionKind::Identifier
			|| (bound && bound->isAddress), std::move(steps) });
	}

	// A copied-in element or member is stale for anything else that reads or writes the same
	// storage during the call: a pointer parameter handed the whole array, or an argument that
	// writes (assignment, a call of a helper) while naming that storage.
	const bool copiedIn = std::any_of(passed.begin(), passed.end(), [](const Passed& p) { return p.temporary; });
	if (copiedIn) {
		const auto mayWrite = [&](const auto& self, const Expression& e) -> bool {
			if (e.kind == ExpressionKind::Assign) {
				return true;
			}
			// A helper writes the caller's storage only through a reference or a pointer parameter.
			if (e.kind == ExpressionKind::Call && e.left->kind == ExpressionKind::Identifier) {
				const auto takesAddress = [](const HelperFunction& helper) {
					return std::any_of(helper.definition->parameters.begin(), helper.definition->parameters.end(),
						[](const Parameter& p) { return p.isMutableReference() || p.type.isPointer; });
				};
				const auto overloads = _overloads.find(e.left->name);
				const auto single = _helpers.find(e.left->name);
				if (overloads != _overloads.end()
					? std::any_of(overloads->second.begin(), overloads->second.end(),
						[&](const HelperFunction* h) { return takesAddress(*h); })
					: single != _helpers.end() && takesAddress(single->second)) {
					return true;
				}
			}
			for (const Expression* child: { e.left.get(), e.right.get() }) {
				if (child && self(self, *child)) return true;
			}
			return std::any_of(e.arguments.begin(), e.arguments.end(),
				[&](const ExpressionPtr& a) { return self(self, *a); });
		};
		std::set<std::string> roots;
		for (const Passed& p: passed) {
			if (p.temporary) roots.insert(p.root);
		}
		for (size_t i = 0; i < call.arguments.size(); ++i) {
			const Parameter& parameter = definition.parameters[first + i];
			if (parameter.isMutableReference()) {
				continue;
			}
			std::set<std::string> names;
			collectIdentifiers(*call.arguments[i], names, false);
			const bool sharesRoot = std::any_of(names.begin(), names.end(),
				[&](const std::string& n) { return roots.count(n) > 0; });
			if ((parameter.type.isPointer && sharesRoot) || mayWrite(mayWrite, *call.arguments[i])) {
				throw CompileError("the call to \"" + definition.name + "\" passes an element or member through "
					"a reference parameter, and another argument reads or writes the same storage "
					"(a pointer to it, or an expression with side effects); the reference is a copy "
					"that is written back after the call, so that is not lowered yet");
			}
		}
	}

	// Two places of one variable that no run can make the same (different members, or different
	// literal indices at the first step they differ) are separate copies in and out, so the callee
	// cannot tell them from two variables. One that is a prefix of the other, or a dynamic index,
	// may overlap and stays refused.
	const auto disjoint = [](const std::vector<AccessStep>& a, const std::vector<AccessStep>& b) {
		for (size_t k = 0; k < a.size() && k < b.size(); ++k) {
			if (a[k].isDereference || a[k].isArrow || b[k].isDereference || b[k].isArrow
				|| a[k].isIndex != b[k].isIndex) {
				return false;
			}
			if (!a[k].isIndex) {
				if (a[k].memberName != b[k].memberName) {
					return true;
				}
				continue;
			}
			const bool literals = a[k].index->kind == ExpressionKind::IntLiteral
				&& b[k].index->kind == ExpressionKind::IntLiteral;
			if (!literals) {
				return false;
			}
			if (a[k].index->intValue != b[k].index->intValue) {
				return true;
			}
		}
		return false;
	};

	for (size_t i = 0; i < passed.size(); ++i) {
		for (size_t j = i + 1; j < passed.size(); ++j) {
			const bool sameRoot = passed[i].root == passed[j].root
				&& passed[i].rootExpr->fileScope == passed[j].rootExpr->fileScope;
			const Binding* bi = findBinding(*passed[i].rootExpr);
			const Binding* bj = findBinding(*passed[j].rootExpr);
			const bool viaAddress = (passed[i].temporary || passed[j].temporary)
				&& ((bi && bi->isAddress) || (bj && bj->isAddress));
			const bool apart = sameRoot && !viaAddress && disjoint(passed[i].steps, passed[j].steps);
			if (!apart && ((sameRoot && (passed[i].temporary || passed[j].temporary)) || viaAddress)) {
				throw CompileError("the call to \"" + definition.name + "\" passes the same variable "
					"through two reference parameters, one of them as a member or element, and the two "
					"places may overlap (one holds the other, or an index is not a literal); that is "
					"not lowered yet");
			}
		}
	}
}

} // namespace mslc
