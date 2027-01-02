package tchecker

import (
	"fox/aster"
	"fox/symbols"
)

func (tc *TypeChecker) checkCallExpr(call *aster.CallExpr) *symbols.Type {
	callee, ok := call.Callee.(*aster.IdentExpr)
	if !ok {
		tc.appendErrorf("invalid call: expected a function name", call.Line)
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	sym, exists := tc.CurrentTable.Resolve(callee.Name)
	if !exists {
		tc.appendErrorf("undefined function: %s", callee.Line, callee.Name)

		rootTable := tc.CurrentTable
		for rootTable.Parent != nil {
			rootTable = rootTable.Parent
		}

		rootTable.Define(callee.Name, &symbols.Symbol{
			Name: callee.Name,
			Kind: "func",
			Type: &symbols.Type{Name: aster.INVALID.String()},
		})
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	if sym.Type == nil || sym.Type.Name == aster.INVALID.String() {
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	if sym.Kind != "func" {
		tc.appendErrorf("%s is not a function", call.Line, callee.Name)
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	argCount := len(call.Args)
	paramCount := len(sym.Params)
	if sym.IsVariadic {
		if argCount < paramCount {
			tc.appendErrorf("too few arguments in call to %s", callee.Line, callee.Name)
		}
	} else {
		if argCount != paramCount {
			tc.appendErrorf("too many or too few arguments in call to %s", callee.Line, callee.Name)
		}
	}

	for i, arg := range call.Args {
		providedType := tc.inferType(arg)

		if i < len(sym.Params) {
			expectedType := sym.Params[i].Type.Name

			if providedType != nil && expectedType != providedType.Name {
				tc.appendErrorf("cannot use %s as %s in argument to %s",
					callee.Line, providedType.Name, expectedType, callee.Name)
			}
		} else if !sym.IsVariadic {
			break
		}
	}

	// Handle functions with no return type
	if sym.Type == nil {
		return &symbols.Type{Name: "void"}
	}

	// Return the function's registered return type (handles both single and multi-return types)
	return sym.Type
}

func (tc *TypeChecker) inferFieldAccessExpr(fa *aster.FieldAccessExpr) *symbols.Type {
	// 1. استنتاج نوع الطرف الأيسر (مثل res)
	lhsType := tc.inferType(fa.Object)
	if lhsType == nil || lhsType.Name == aster.INVALID.String() {
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	// 2. البحث عن الـ Struct Symbol الخاص به في جدول الرموز
	structSym, exists := tc.CurrentTable.Resolve(lhsType.Name)
	if !exists {
		tc.appendErrorf("undefined type %s", fa.Line, lhsType.Name)
		return &symbols.Type{Name: aster.INVALID.String()}
	}

	// 3. البحث عن الحقل المطلوب بداخل الـ Struct
	for _, field := range structSym.Fields {
		if field.Name == fa.Field {
			return field.Type
		}
	}

	tc.appendErrorf("type %s has no field %s", fa.Line, lhsType.Name, fa.Field)
	return &symbols.Type{Name: aster.INVALID.String()}
}

// checkExpr visits, decorates nodes with their resolved types, and validates individual expressions.
func (tc *TypeChecker) checkExpr(expr aster.Expres) {
	if expr == nil {
		return
	}

	switch e := expr.(type) {

	case *aster.CallExpr:
		// Traverse and validate arguments
		for _, arg := range e.Args {
			tc.checkExpr(arg)
		}

		resolvedType := tc.checkCallExpr(e)
		if calleeIdent, ok := e.Callee.(*aster.IdentExpr); ok {
			calleeIdent.Type = resolvedType
		}

	case *aster.IdentExpr:
		if tc.CurrentTable != nil {
			sym, exists := tc.CurrentTable.Resolve(e.Name)
			if !exists {
				if tc.poisonedExprs[e] {
					e.Type = newType(aster.INVALID.String(), 0, false)
					return
				}
				tc.poisonedExprs[e] = true
				tc.appendErrorf("undefined identifier: %s", e.Line, e.Name)
				e.Type = newType(aster.INVALID.String(), 0, false)
			} else if sym.Type != nil {
				e.Type = &symbols.Type{
					Name:     sym.Type.Name,
					PtrDepth: sym.Type.PtrDepth,
					IsArray:  sym.Type.IsArray,
					Size:     sym.Type.Size,
				}
			}
		}

	case *aster.IndexExpr:
		tc.checkExpr(e.Target)
		targetType := tc.inferType(e.Target)
		if !isInvalidType(targetType) && !targetType.IsArray {
			tc.appendErrorf("cannot index into non-array type", e.Line)
		}

	case *aster.BinaryExpr:
		tc.checkExpr(e.Left)
		tc.checkExpr(e.Right)

		leftType := tc.inferType(e.Left)
		rightType := tc.inferType(e.Right)

		if !isInvalidType(leftType) && !isInvalidType(rightType) {
			switch e.Op {
			case "==", "!=", "<", ">", "<=", ">=", "&&", "||":
				// Comparison/Logical expressions always valid if operands are valid
			default:
				if leftType.Name != rightType.Name || leftType.IsArray != rightType.IsArray {
					tc.appendErrorf("type mismatch: %s and %s", e.Line, leftType.Name, rightType.Name)
				}
			}
		}

	case *aster.UnaryExpr:
		tc.checkUnaryExpr(e)

	case *aster.BoolExpr, *aster.IntExpr, *aster.StringExpr:
		// Literals require type inference attachment
		tc.inferType(e)

	default:
		tc.inferType(expr)
	}
}

func (tc *TypeChecker) checkBinaryExpr(expr *aster.BinaryExpr) *symbols.Type {
	invalid := &symbols.Type{Name: aster.INVALID.String(), IsArray: false}

	// 1. Get types of both sides
	leftType := tc.inferType(expr.Left)
	rightType := tc.inferType(expr.Right)

	// 2. Safety check for nil or already-invalid types
	if leftType == nil || rightType == nil ||
		leftType.Name == aster.INVALID.String() || rightType.Name == aster.INVALID.String() {
		return invalid
	}

	// 3. Strict check: Compare Name, IsArray, and PtrDepth (allowing pointer == nil)
	isNilCheck := (expr.Op == "==" || expr.Op == "!=") &&
		((leftType.PtrDepth > 0 && rightType.Name == "nil") ||
			(rightType.PtrDepth > 0 && leftType.Name == "nil"))

	if !isNilCheck {
		if leftType.Name != rightType.Name ||
			leftType.IsArray != rightType.IsArray ||
			leftType.PtrDepth != rightType.PtrDepth {
			tc.appendErrorf("type error: mismatch between %s and %s", expr.Line, leftType, rightType.String())
			return invalid
		}
	}

	// 4. Determine result type and validate allowed operand types per operator
	switch expr.Op {
	case "&&", "||":
		if leftType.Name != "bool" || leftType.PtrDepth > 0 || leftType.IsArray {
			tc.appendErrorf(
				"type error: operator '%s' requires bool operands, got %s", expr.Line, expr.Op, leftType.String())
			return invalid
		}
		return &symbols.Type{Name: "bool", IsArray: false}

	case "==", "!=":
		if leftType.IsArray {
			tc.appendErrorf("type error: cannot compare arrays directly with '%s'", expr.Line, expr.Op)
			return invalid
		}
		return &symbols.Type{Name: "bool", IsArray: false}

	case "<", ">", "<=", ">=":
		if !isNumericType(leftType) {
			tc.appendErrorf(
				"type error: operator '%s' requires numeric operands, got %s", expr.Line, expr.Op, leftType.String())
			return invalid
		}
		return &symbols.Type{Name: "bool", IsArray: false}

	case "%":
		if !isIntegerType(leftType) {
			tc.appendErrorf(
				"type error: operator '%%' requires integer operands, got %s", expr.Line, leftType.String())
			return invalid
		}
		return leftType

	case "+", "-", "*", "/":
		if !isNumericType(leftType) {
			tc.appendErrorf(
				"type error: operator '%s' requires numeric operands, got %s", expr.Line, expr.Op, leftType.String())
			return invalid
		}
		return leftType

	default:
		tc.appendErrorf(
			"type error: unknown binary operator '%s'", expr.Line, expr.Op)
		return invalid
	}
}

func isIntegerType(t *symbols.Type) bool {
	if t.PtrDepth > 0 || t.IsArray {
		return false
	}
	switch t.Name {
	case "int", "int8", "int16", "int32", "int64", "uint", "uint8", "uint16", "uint32", "uint64":
		return true
	}
	return false
}

func isNumericType(t *symbols.Type) bool {
	if isIntegerType(t) {
		return true
	}
	return t.PtrDepth == 0 && !t.IsArray && (t.Name == "float" || t.Name == "float32" || t.Name == "float64")
}
